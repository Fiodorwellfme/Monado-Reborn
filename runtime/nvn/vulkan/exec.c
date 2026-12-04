#include "../../ui/menu.h"
#include "hdr_layout_programs.h"
#include "../../staging_copy.h"
#include "../../render_policy.h"
#include "../../descriptor_cache.h"
#include "../../resource_policy.h"
// Executes recorded NVN command lists with Vulkan (port of renderer.m; same structure, same behaviour).
#include "../../diag/diag.h"
#include "../../fast_sync.h"
#include "../../kernel.h"
#include "../../platform.h"
#include "../../host/utf8_path.h"  // (a GLSL override must be a regular file read through the UTF-8 wrappers)
#include <SDL3/SDL_cpuinfo.h>
#include <SDL3/SDL_timer.h>
#include <float.h>
#include <math.h>
#include <stdarg.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#ifdef __linux__
#include <unistd.h>  // [XCDE] T-LINUX-GTT: dup/close of the dma-buf fd
#endif

#include "../../kernel.h"
#include "shaders.h"
#include "vk.h"
#include "vkq.h"  // [XCDE] T-LINUX-THREE: ordered recording worker
#include "../../hle/foliage_distance.h"
#include "cliff_batch.h"  // [XCDE] T-CLIFF-BATCH
#include "batch_census.h"  // [XCDE] XCDE_BATCH_CENSUS=1
#include "draw_cull.h"
#include "draw_material.h"
#include "shader_analysis.h"
#include "bloom_prefilter.h"  // [XCDE] T-BLOOM-PREFILTER
#include "char_light.h"       // [XCDE] GitHub #58 / #268: deferred character local-light scaling
#include "cpu_writers.h"  // [XCDE] T-CPU-WRITERS
#include "bloom.h"  // [XCDE] T-WATER-BLOOM
#include "gtao.h"  // [XCDE] GitHub #178 / #125: native per-frame physical-resolution GTAO
#include "temporal.h"
#include "tex_resize.h"
void vk_watch(VkImage dst, const char *site);  // [XCDE] debugging: log writes to a watched image
static VkImage g_watch_img;
#include "../renderer.h"
#include "../../settings.h"
#include "../../ui_scale.h"  // [XCDE] GitHub #121
#include "../../env_cache.h"  // (last: cached getenv)

static void fb_stats_flush(void);  // (T161, below)
static void xsh_flush_dirty(VkCommandBuffer cb);  // [XCDE] Phase 2B: deferred store-mirror copies (below)
static const void *cw_program(uint64_t fingerprint, uint64_t code);  // [XCDE] T-CPU-WRITERS (below)
static int cw_novr;
static uint64_t cw_remap_storage(uint64_t addr, uint64_t *size);
static void cw_on_gmem_grow(void);
static void cw_reset(void);
static void cw_note_submit(uint64_t seq);
static void gw_note_gpu_store_range(uint64_t lo, uint64_t hi);
static uint64_t gw_stat_spill, gw_stat_merge;  // [XCDE] #337: windows written back to the heap (gw_spill) / merged (gw_merge)
static void gw_note_gpu_store_stage(int stage);
static void gw_reset(void);
static bool xsh_dirty_any;                          // (a mirror has a deferred range: vk_end_pass must copy it)
static bool stg_trace_on(void);    // [XCDE] Phase 0 diagnostics (below)
static bool stg_trace_room(void);
static void feedback_forget_image(VkImage image);
static uint64_t stat_build_waits, stat_build_wait_ns;  // (T174)
static void prewarm_pump(void);  // (T163, below)
static uint64_t stat_prewarm_progs, stat_prewarm_pipes;
static int pw_npending;
#define PL_MAX 4096  // [XCDE] T218: (was 1024; an area registers ~1,000 programs at once)
static void *pl_pending[PL_MAX];  // [XCDE] T211: programs whose shader libraries are prebuilt once translated
static int pl_npending;
static int lv_npending;  // [XCDE] T212: variant library jobs waiting for their program (lv_pending, below)
// [XCDE] T136: paused transform feedback captures, by control buffer address (where NVN keeps the write position)
static struct { uint64_t ctrl, written; } xfb_ctrl[16];
static int n_xfb_ctrl;
static unsigned xfb_ctrl_rr;
static int xfb_ctrl_find(uint64_t ctrl) { for (int i = 0; i < n_xfb_ctrl; i++) if (xfb_ctrl[i].ctrl == ctrl) return i; return -1; }
static uint64_t g_draws_total;  // [XCDE] T240 (XCDE_TRACE_PRESENT: draws in each presented frame)
uint64_t vk_draws_total(void) { return g_draws_total; }
static uint64_t stat_draws, stat_skipped, stat_passes, stat_dispatches, stat_wait_ns, stat_flushes, stat_feedback_copies;
static uint64_t stat_starve_submits;  // [XCDE] split_submit: submissions handed over because the GPU had run dry
static uint64_t fb_color_bytes, fb_4k_color_bytes, fb_snapshot_hits;
static uint64_t fb_region_copies, fb_region_skips, fb_region_full, fb_half_res_copies;
static bool fb_regions;
static uint64_t feedback_untracked_writes = 1;
static bool depth_prepass;
static uint64_t depth_prepass_groups, guest_depth_draws;
static bool gpu_draw_cull;
static bool gpu_draw_geometry;
static bool gpu_draw_shared_depth;
static bool gpu_draw_materials;
static uint64_t material_buckets, material_gpu_buckets, equivalent_programs, shared_depth_buckets;
static uint64_t gpu_geometry_buckets, gpu_geometry_bytes, gpu_geometry_reuses;
static uint64_t gpu_geometry_resident_bytes;
static uint64_t gpu_draw_groups, sorted_depth_groups, gpu_draw_heap_dependencies;
static uint64_t gpu_draw_mesh_bounds, gpu_draw_bounds_hits;
static uint64_t instance_heap_binds, instance_cached_binds, instance_ring_binds;
static bool instance_audit;
static uint32_t opaque_batch_max_triangles;
static uint64_t stat_subset_kept, stat_clear_saved;  // [XCDE] pass-break reductions (subset RT continuation, 0-draw clear elision)
static struct { uint32_t bits; uint64_t total, in_pass, no_memwr; } bar_hist[16];
static int bar_hist_n;
// [XCDE] Which skip site drops draws: counts per source line, the first few occurrences are logged.
static void skip_note(int line) {
    static int counts[8192];
    if (line >= 0 && line < 8192) {
        int n = ++counts[line];
        if ((n & (n - 1)) == 0) LOG("[vk] draw skipped at exec.c:%d (%d so far)""%c", line, n, 10);
    }
}
#define SKIPPED() (stat_skipped++, skip_note(__LINE__))
static uint64_t stat_upload_bytes;
// [XCDE] Perf: 32-byte DescFastEntry so both ways of desc_fast[slot] fit in a single 64-byte cache line (128 KB total).
#define DESC_FAST_SETS 2048
typedef struct { uint64_t h1, h2; VkDescriptorSet handle; uint32_t seq, count; } DescFastEntry;
static DescFastEntry desc_fast[DESC_FAST_SETS][2] __attribute__((aligned(64)));
static uint8_t desc_fast_rr[DESC_FAST_SETS];
static uint64_t metric_desc_hits, metric_desc_updates, metric_gmem_upload, metric_gmem_readback;
// LARECOMP_VK_PROF=1: render-thread time per category in the fps log (exec = whole command lists, draw = draw(),
// sets = descriptor sets incl. cbuf copies, vtx = index scan + vertex copies, submit = vkQueueSubmit2)
static int prof = -1;
static bool metrics_on;
static uint64_t prof_exec, prof_draw, prof_sets, prof_vtx, prof_submit, prof_pre, prof_key, prof_dyn, prof_tex, prof_up, prof_gpu;
static VkQueryPool prof_qp;
static uint64_t prof_same_pipe, prof_same_prog;  // (profiler: draws repeating the previous draw's program / pipeline)
static _Atomic uint64_t stat_gpl_cached, stat_gpl_linked, stat_gpl_libs, stat_gpl_opt;  // [XCDE] T188 (stats line)
static uint32_t pipe_count(void);  // (stats line)
static uint64_t cum_exec, cum_wait, cum_draws, cum_submits;  // (profiling) never reset: hitch log
static uint32_t prof_end_line[16384];  // passes ended, by the exec.c line that ended them (0: submit / present)
uint64_t prof_views_created;  // textures.c vk_image_view cache misses
uint64_t prof_up_ns = ~0ull;  // textures.c upload checks (~0: profiling off)
#define PROF_T0() uint64_t prof_t0_ = prof ? SDL_GetTicksNS() : 0
#define PROF_ADD(v) do { if (prof) v += SDL_GetTicksNS() - prof_t0_; } while (0)
static _Atomic int stat_compiles;
// [XCDE] hitch log (device.c): cumulative pipeline-build and wait times, read at each present
static _Atomic uint64_t hc_cached_ns, hc_link_ns, hc_whole_ns, hc_cached_n, hc_link_n, hc_whole_n;
static uint64_t hc_wait_ns, hc_wait_n, hc_upload;
static uint64_t op_counts[CMD_COUNT];
static uint64_t cliff_batch_groups, cliff_batch_saved;  // [XCDE] T-CLIFF-BATCH (stats)
static VkCliffBatch cliff_batch_pending;                // the current draw's group (draws > 1: instanced)
static uint64_t mdi_batch_groups, mdi_batch_saved;      // [XCDE] MDI batch stats
static struct { const CmdRec *next; uint32_t draws; bool replay_state; } mdi_batch_pending;
bool g_debug_frame;
static char stats_text[2048];
static double vc_bytes_mb(void);  // [XCDE] T169 (memory report)
static int ring_chunks(void);
void vk_collect_dead(void);

// ================================================================== submissions
// A submission = optional upload command buffer + the main one, signalling the timeline with its number.
#define SUBS 8
static struct {
    VkBuffer buffer;
    VmaAllocation memory;
    uint64_t seq, used;
} cull_arena[SUBS];
static VkPipeline cull_pipeline;
static VkPipelineLayout cull_layout;
static VkDescriptorSetLayout cull_set_layout;
typedef struct {
    VkDescriptorSet set;
    uint32_t draw_count;
} CullJob;
enum {
    CULL_JOBS_PER_SUBMIT = 128,
    CULL_MESH_VERTICES = 65536,
    CULL_VERTICES_PER_SUBMIT = 4 * CULL_MESH_VERTICES,
    CULL_VERTICES_PER_GROUP = 64,
    CULL_BOUNDS_BYTES = 8 * sizeof(uint32_t),
    CULL_WRITES_PER_SUBMIT = 128,
    CULL_GEOMETRY_COPIES = 256,
    CULL_GEOMETRY_BYTES = 4 * 1024 * 1024,
};
typedef struct {
    VkBuffer geometry;
    uint32_t position[4];
    VkDescriptorBufferInfo bounds;
    VkDescriptorSet set;
    uint32_t groups;
} CullMesh;
typedef struct {
    uint64_t begin, end;
} CullWrite;
typedef struct {
    VkCommandBuffer main, upload;
    bool main_begun, upload_begun, ts, upload_ts;  // ts: GPU timestamps written (profiling)
    bool skin_open, skin_dyn;  // [XCDE] T-SKIN-HOIST: the upload buffer's writer rendering is open / its dynamic state set
    uint64_t seq;
    uint64_t gpu_frame; // T260: native frame owning this timestamp pair
    uint64_t tl_frame;  // [XCDE] XCDE_FRAME_TL: the game frame this submission belongs to (0: not yet read / none)
    VkDescriptorPool pools[16];
    int npools, cur_pool;
    bool cull_unknown_write;
    uint32_t cull_writes, cull_jobs, cull_meshes, cull_vertices;
    CullWrite writes[CULL_WRITES_PER_SUBMIT];
    CullJob cull[CULL_JOBS_PER_SUBMIT];
    CullMesh meshes[CULL_JOBS_PER_SUBMIT];
    VkBuffer geometry, geometry_source;
    VmaAllocation geometry_memory;
    VkDeviceSize geometry_used;
    uint32_t geometry_copies;
    VkBufferCopy geometry_ranges[CULL_GEOMETRY_COPIES];
    VkBuffer geometry_cached_source;
    uint32_t geometry_cached_count;
    struct {
        VkBufferCopy range;
        uint32_t generation;
    } geometry_cached[CULL_GEOMETRY_COPIES];
} Sub;
uint64_t renderer_present_count(void);
static Sub subs[SUBS];
static struct { uint64_t tag, ns, upload_ns; } gpu_frames[32];
static uint64_t gpu_last_tag;
static double gpu_last_ms=-1;
static unsigned gpu_timestamp_bits;
static bool compile_jobs_pending(void);
// [XCDE] GitHub #39: the detailed performance overlay shows GPU time per frame, so it turns the timestamps on too.
static _Atomic bool g_overlay_gpu_timing;
void vk_overlay_gpu_timing(bool on) { atomic_store(&g_overlay_gpu_timing, on); }
int vk_tl_on(void);
static bool gpu_timing_wanted(void) {
    return prof || vk_tl_on() || g_settings.res_mode==RES_DYNAMIC || atomic_load(&g_overlay_gpu_timing);
}
static void resolve_gpu_time(Sub *s, int index) {
    if (!s->ts) return;
    uint64_t t[4];
    if (vkGetQueryPoolResults(g_vk.dev, prof_qp, (uint32_t)index*4, s->upload_ts ? 4 : 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT)!=VK_SUCCESS) return;
    uint64_t ticks=xcde_timestamp_delta(t[0],t[1],gpu_timestamp_bits);
    uint64_t uticks=s->upload_ts ? xcde_timestamp_delta(t[2],t[3],gpu_timestamp_bits) : 0;
    uint64_t ns=(uint64_t)((ticks+uticks)*g_vk.props.limits.timestampPeriod);
    uint64_t uns=(uint64_t)(uticks*g_vk.props.limits.timestampPeriod);
    unsigned slot=(unsigned)(s->gpu_frame%32);
    if (gpu_frames[slot].tag!=s->gpu_frame+1) { gpu_frames[slot].tag=s->gpu_frame+1; gpu_frames[slot].ns=0; gpu_frames[slot].upload_ns=0; }
    gpu_frames[slot].ns+=ns;
    gpu_frames[slot].upload_ns+=uns;
    if (prof) prof_gpu+=ns;
    s->ts=false;
}
double vk_native_gpu_ms(void) {
    // T260: only completed submissions; no WAIT flag or extra timeline wait. Sum every piece of a native frame.
    if (!gpu_timing_wanted()) return -1;
    if (compile_jobs_pending()) return -2; // T260: resolution cannot fix first-use compiler stalls
    if (!prof_qp) return -1;
    uint64_t done=vk_completed_seq(), frame=renderer_present_count();
    for (int i=0;i<SUBS;i++) if (subs[i].ts && subs[i].seq<=done) resolve_gpu_time(&subs[i],i);
    for (unsigned j=0;j<32;j++) {
        uint64_t tag=gpu_frames[j].tag;
        if (!tag || tag<=gpu_last_tag || tag>frame) continue;
        bool pending=false;
        for (int i=0;i<SUBS;i++) if (subs[i].ts && subs[i].gpu_frame+1==tag) pending=true;
        if (!pending) { gpu_last_tag=tag; gpu_last_ms=gpu_frames[j].ns/1e6; }
    }
    return gpu_last_tag && frame+1-gpu_last_tag<=12 ? gpu_last_ms : -1;
}
static int cur_sub;
static void ss_forget(void);
static void dyn_defaults(VkCommandBuffer cb);
static uint64_t submit_seq;  // last submitted
static pthread_mutex_t seq_lock = PTHREAD_MUTEX_INITIALIZER;
static bool in_pass;
typedef struct {
    uint32_t color_mask;
    VkClearColorValue color[8];
    bool depth, stencil;
    float dval;
    uint32_t sval;
} PendingClear;
static PendingClear pending_clear;
static void begin_pass(void);
static bool try_fast_flush_clear(void);
static void flush_pending_clear(void) {
    if (pending_clear.color_mask || pending_clear.depth || pending_clear.stencil) {
        if (!try_fast_flush_clear()) begin_pass();
    }
}
static uint64_t tmp_scene_frame = ~0ull;  // [XCDE] T213: the last frame with a scene draw (jittered)
static uint64_t tmp_presented_scene_frame = ~0ull;  // [XCDE] #168: the last frame whose jittered 3D scene reached the presented image
static TexBackend *pass_dbg_rt;  // [XCDE] colour 0 of the open pass (the debug dump must save the pass's own target, not st.rt's)
static bool tmp_provenance_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("XCDE_TMP_SCENE_PROVENANCE"); on = !e || atoi(e) != 0; }
    return on != 0;
}

uint64_t vk_completed_seq(void) {
    uint64_t v = 0;
    VK_CHECK(vkGetSemaphoreCounterValue(g_vk.dev, g_vk.timeline, &v));  // [XCDE] T128 (upstream #127): not an unusable value
    return v;
}

// (LARECOMP_VK_PROF) waits on the GPU by cause: the caller names it in wait_why just before waiting
static __thread const char *wait_why;
// [XCDE] T240: where the render worker is (the stall watchdog prints it: the rare freeze while loading a save had the
// game waiting for the worker, which never answered, and the dump listed guest threads only)
const char *volatile g_rq_where = "not started";
volatile uint64_t g_rq_where_ns;
static __thread bool tl_rq_worker;  // (only the worker's own steps: game threads wait on the GPU too)
void vk_rq_at(const char *where) { if (tl_rq_worker) g_rq_where = where, g_rq_where_ns = plat_now_ns(); }
static struct { const char *why; uint64_t ns, n; } wait_tab[12];
static pthread_mutex_t wait_tab_lock = PTHREAD_MUTEX_INITIALIZER;
static void wait_account(uint64_t ns) {
    const char *why = wait_why ? wait_why : "other";
    wait_why = NULL;
    pthread_mutex_lock(&wait_tab_lock);
    for (int i = 0; i < 12; i++)
        if (!wait_tab[i].why || wait_tab[i].why == why) { wait_tab[i].why = why; wait_tab[i].ns += ns; wait_tab[i].n++; break; }
    pthread_mutex_unlock(&wait_tab_lock);
}

static void cq_resolve_done(uint64_t done);

// T252: the render thread owns readback memory; other waiters must not touch its cache state.
static void readback_sync(uint64_t completed);
static void ring_flush(uint64_t pending);
// [PERF-V5] the host-read barrier is only needed on submissions that really carry a GPU->CPU readback / guest-heap store
static atomic_bool host_read_pending;
// [XCDE] XCDE_FRAME_TL=1 (diagnostics): where a frame's time goes between the game's frame-end wait and the GPU. A game
// frame runs from one return of the game's frame limiter wait (nvnSyncWait from 0x70005bd038) to the next. Steps are
// stamped on the game thread (command lists queued, the limiter wait), the render worker (each job, each submission)
// and the GPU (each submission's begin / end timestamps, put on the host clock by the smallest "seen done - GPU end").
// Every 240 game frames the averages are logged as "[tl]". Off: one predictable branch per stamp.
typedef struct {
    uint64_t id, start, list_first, list_last, exec_first, exec_end, vsub_first, vsub_last;
    uint64_t wait_begin, wait_ticket, wait_end, gpu_first, gpu_last, gpu_busy;  // (gpu_*: GPU ns)
    uint32_t lists, vsubs, jobs;
    uint64_t sub_host[8], sub_b[8], sub_e[8], sub_draws[8], sub_seq[8], sub_ub[8], sub_ue[8];  // (the first 8 submissions, for the detail line)
} TlFrame;
#define TL_N 16
static TlFrame tl_fr[TL_N];
static uint64_t tl_game = 1;  // the game frame being built (game thread; read by the others under tl_lock)
static __thread uint64_t tl_job;  // render worker: the game frame of the job being run
static int64_t tl_off;
static bool tl_cal;
static pthread_mutex_t tl_lock = PTHREAD_MUTEX_INITIALIZER;
enum { TL_LIST, TL_EXEC_BEGIN, TL_EXEC_END, TL_VSUB, TL_WAIT_BEGIN, TL_WAIT_TICKET, TL_WAIT_END };
int vk_tl_on(void) {
    static int on = -1;
    if (__builtin_expect(on < 0, 0)) { const char *e = getenv("XCDE_FRAME_TL"); on = e && atoi(e) != 0; }
    return on;
}
static TlFrame *tl_get(uint64_t f) {
    TlFrame *t = &tl_fr[f % TL_N];
    if (t->id != f) { memset(t, 0, sizeof *t); t->id = f; }
    return t;
}
uint64_t vk_tl_frame(void) {
    pthread_mutex_lock(&tl_lock);
    uint64_t f = tl_game;
    pthread_mutex_unlock(&tl_lock);
    return f;
}
static void tl_report(const TlFrame *t);
void vk_tl_event(int ev, uint64_t f) {
    if (!vk_tl_on()) return;
    uint64_t now = plat_now_ns();
    pthread_mutex_lock(&tl_lock);
    if (!f) f = ev == TL_LIST || ev >= TL_WAIT_BEGIN ? tl_game : tl_job;
    TlFrame *t = tl_get(f);
    switch (ev) {
    case TL_LIST: if (!t->list_first) t->list_first = now; t->list_last = now; t->lists++; break;
    case TL_EXEC_BEGIN: if (!t->exec_first) t->exec_first = now; t->jobs++; break;
    case TL_EXEC_END: t->exec_end = now; break;
    case TL_VSUB:
        if (!t->vsub_first) t->vsub_first = now;
        t->vsub_last = now;
        if (t->vsubs < 8) { t->sub_host[t->vsubs] = now; t->sub_draws[t->vsubs] = g_draws_total; t->sub_seq[t->vsubs] = submit_seq + 1; }
        t->vsubs++;
        break;
    case TL_WAIT_BEGIN: t->wait_begin = now; break;
    case TL_WAIT_TICKET: t->wait_ticket = now; break;
    case TL_WAIT_END: {
        t->wait_end = now;
        tl_game = f + 1;
        tl_get(f + 1)->start = now;
        if (f > 2) {  // (frame f - 2: its GPU work is read by now - the limiter waited for frame f's)
            TlFrame done = tl_fr[(f - 2) % TL_N];
            if (done.id == f - 2) tl_report(&done);
        }
        break;
    }
    }
    pthread_mutex_unlock(&tl_lock);
}
// (objects.c nvnSyncWait, the game's frame limiter wait only)
void vk_tl_limiter(int phase) { vk_tl_event(phase == 0 ? TL_WAIT_BEGIN : phase == 1 ? TL_WAIT_TICKET : TL_WAIT_END, 0); }
// (any GPU wait that returned) the timestamps of the finished submissions not read yet
static void tl_read_gpu(uint64_t done) {
    uint64_t now = plat_now_ns();
    pthread_mutex_lock(&tl_lock);
    for (int i = 0; i < SUBS; i++) {
        Sub *s = &subs[i];
        if (!s->tl_frame || s->seq > done) continue;
        uint64_t t[2];
        if (vkGetQueryPoolResults(g_vk.dev, prof_qp, (uint32_t)i * 4, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            double per = g_vk.props.limits.timestampPeriod;
            uint64_t b = (uint64_t)((double)t[0] * per), e = (uint64_t)((double)t[1] * per);
            int64_t cand = (int64_t)now - (int64_t)e;
            if (!tl_cal || cand < tl_off) tl_off = cand, tl_cal = true;
            TlFrame *f = tl_get(s->tl_frame);
            if (!f->gpu_first || b < f->gpu_first) f->gpu_first = b;
            if (e > f->gpu_last) f->gpu_last = e;
            if (e > b) f->gpu_busy += e - b;
            uint64_t u[2] = {0, 0};
            if (s->upload_ts && vkGetQueryPoolResults(g_vk.dev, prof_qp, (uint32_t)i * 4 + 2, 2, sizeof u, u, 8, VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
                u[0] = u[1] = 0;
            for (uint32_t k = 0; k < f->vsubs && k < 8; k++)
                if (f->sub_seq[k] == s->seq) {
                    f->sub_b[k] = b, f->sub_e[k] = e;
                    f->sub_ub[k] = s->upload_ts ? (uint64_t)((double)u[0] * per) : 0;
                    f->sub_ue[k] = s->upload_ts ? (uint64_t)((double)u[1] * per) : 0;
                }
        }
        s->tl_frame = 0;
    }
    pthread_mutex_unlock(&tl_lock);
}
static const char *tl_upl(const TlFrame *t, uint32_t k) {  // (upload command buffer of submission k: begin-end)
    static char b[48];
    snprintf(b, sizeof b, " up %.3f-%.3f", ((double)((int64_t)t->sub_ub[k] + tl_off) - (double)t->start) / 1e6,
             ((double)((int64_t)t->sub_ue[k] + tl_off) - (double)t->start) / 1e6);
    return b;
}
static void tl_report(const TlFrame *t) {
    // (under tl_lock) sums of the steps over 240 complete frames
    enum { K = 14 };
    static double sum[K];
    static uint64_t n, prev_gpu_last;
    static const char *const name[K] = {"frame", "game build to 1st list", "lists span", "list to worker",
                                        "worker to 1st submit", "1st submit to GPU start", "GPU span", "GPU busy",
                                        "GPU end to wait end", "limiter wait", "of it worker wait", "GPU idle before frame",
                                        "GPU gaps between submissions", "submit to GPU start (mean)"};
    if (!t->start || !t->list_first || !t->exec_first || !t->vsub_first || !t->gpu_first || !t->wait_end || !tl_cal) {
        prev_gpu_last = t->gpu_last;
        return;
    }
    double g0 = (double)((int64_t)t->gpu_first + tl_off), g1 = (double)((int64_t)t->gpu_last + tl_off);
    double v[K] = {(double)(t->wait_end - t->start), (double)(t->list_first - t->start), (double)(t->list_last - t->list_first),
                   (double)(t->exec_first - t->list_first), (double)(t->vsub_first - t->exec_first), g0 - (double)t->vsub_first,
                   g1 - g0, (double)t->gpu_busy, (double)t->wait_end - g1,
                   t->wait_begin ? (double)(t->wait_end - t->wait_begin) : 0,
                   t->wait_begin && t->wait_ticket ? (double)(t->wait_ticket - t->wait_begin) : 0,
                   prev_gpu_last ? (double)(t->gpu_first - prev_gpu_last) : 0, 0, 0};
    {
        uint32_t ns = t->vsubs < 8 ? t->vsubs : 8, nl = 0;
        for (uint32_t k = 0; k < ns; k++) {
            if (!t->sub_b[k]) continue;
            uint64_t b = t->sub_ub[k] && t->sub_ub[k] < t->sub_b[k] ? t->sub_ub[k] : t->sub_b[k];
            if (k && t->sub_e[k - 1] && b > t->sub_e[k - 1]) v[12] += (double)(b - t->sub_e[k - 1]);
            v[13] += (double)((int64_t)b + tl_off) - (double)t->sub_host[k];
            nl++;
        }
        if (nl) v[13] /= nl;
    }
    prev_gpu_last = t->gpu_last;
    for (int k = 0; k < K; k++) sum[k] += v[k];
    if (++n < 240) return;
    char line[1024];
    int o = snprintf(line, sizeof line, "[tl] frames %llu (lists %u jobs %u submits %u):", (unsigned long long)t->id,
                     t->lists, t->jobs, t->vsubs);
    for (int k = 0; k < K && o < (int)sizeof line - 64; k++) o += snprintf(line + o, sizeof line - o, "%s %s %.3f", k ? "," : "", name[k], sum[k] / n / 1e6);
    LOG("%s ms\n", line);
    // (this frame's submissions: host submit time, GPU begin / end, relative to the frame start; draws since the last)
    o = snprintf(line, sizeof line, "[tl]   frame %llu submissions (ms from frame start: submit / GPU begin-end, draws):", (unsigned long long)t->id);
    for (uint32_t k = 0; k < t->vsubs && k < 8 && o < (int)sizeof line - 80; k++)
        o += snprintf(line + o, sizeof line - o, " [%.3f /%s %.3f-%.3f, %llu]", (t->sub_host[k] - t->start) / 1e6,
                      t->sub_ub[k] ? tl_upl(t, k) : "",
                      ((double)((int64_t)t->sub_b[k] + tl_off) - (double)t->start) / 1e6, ((double)((int64_t)t->sub_e[k] + tl_off) - (double)t->start) / 1e6,
                      (unsigned long long)(t->sub_draws[k] - (k ? t->sub_draws[k - 1] : t->sub_draws[0])));
    LOG("%s\n", line);
    memset(sum, 0, sizeof sum);
    n = 0;
}
void vk_wait_seq(uint64_t seq) {
    if (!seq) { wait_why = NULL; return; }
    VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &g_vk.timeline,
                              .pValues = &seq};
    uint64_t t0 = plat_now_ns();
    const char *was = g_rq_where;
    vk_rq_at(wait_why ? wait_why : "GPU wait");
    VkResult r = vkWaitSemaphores(g_vk.dev, &wi, 10ull * 1000000000ull);
    if (tl_rq_worker) g_rq_where = was;
    uint64_t dt = plat_now_ns() - t0;
    stat_wait_ns += dt;
    cum_wait += dt;
    wait_account(dt);
    // [XCDE] T128 (upstream LASRecomp #127, hjqcan): a timed-out wait is fatal - the callers go on to reset descriptor
    // pools and command buffers the GPU may still be using
    if (r == VK_TIMEOUT) {
        extern void vk_devlost_dump(void);
        vk_devlost_dump();
        FATAL("[vk] GPU did not finish submission %llu within 10 s (hang or device lost)\n", (unsigned long long)seq);
    } else if (r == VK_SUCCESS) { readback_sync(seq); cq_resolve_done(seq); if (vk_tl_on()) tl_read_gpu(seq); }  // (the game reads its timing counters after waiting)
    else {
        extern void vk_devlost_dump(void);
        vk_devlost_dump();
        vk_device_fault_report();
        FATAL("vkWaitSemaphores: %d (device lost)\n", r);
    }
}

uint64_t vk_pending_seq(void) { return submit_seq + 1; }

// ---- the game's GPU timing counters (nvnCommandBufferReportCounter, two per frame)
// The game times its GPU work with these and drops to 30 fps when frames look slow. They used to get the host clock
// at translation time, so our command translation counted as GPU time: busy scenes (outdoors, ~400 draws) looked slow
// and the game locked itself at 30 even on fast GPUs, at any resolution. Now each counter also records a GPU
// timestamp at its place in the command stream; once that submission is done (the game waits on its fence before
// reading - on the Switch the GPU writes them too) the GPU time replaces the provisional host value, in the host
// clock's terms (offset calibrated at each resolve: a timestamp can't be later than the moment its submission is seen
// done). LARECOMP_VK_COUNTER=cpu: host clock only; =frozen: one value per presented frame (test); =legacy: the host
// clock in ns instead of GPU ticks, as before (test: reproduces the locked 30).
#define CQ_MAX 64
typedef struct { VkQueryPool pool; uint32_t n; uint64_t seq; uint64_t *out[CQ_MAX]; } CounterQ;
static CounterQ cq[SUBS];
static pthread_mutex_t cq_lock = PTHREAD_MUTEX_INITIALIZER;
static int64_t cq_offset;  // host ns - GPU ns (the smallest seen)
// Counter timestamps are in the Switch GPU's ticks (614.4 MHz): the game converts the difference to ns itself
// (x 625 / 384). Writing ns made every GPU time look 1.63x as long.
static uint64_t ns_to_gpu_ticks(uint64_t ns) { return (uint64_t)((unsigned __int128)ns * 384 / 625); }
static bool cq_calibrated;
static int counter_mode = -1;  // 0 cpu, 1 frozen, 2 gpu
static uint64_t stat_counters_gpu;

static int vk_counter_mode(void) {
    if (counter_mode < 0 && diag_deterministic()) counter_mode = 1;  // [XCDE] T029: one virtual timestamp per frame
    if (counter_mode < 0) {
        const char *e = getenv("LARECOMP_VK_COUNTER");
        // [XCDE] GitHub #29: the game lowers its scene resolution (to 70 %) from these GPU times, then stretches the image
        // itself before the upscalers: with frame lag the GPU never idles, the times always looked slow, and FSR / DLSS
        // got an 896x504 scene - blurry standing still, the jitter magnified. Its timer pairs (start / end slots 32 bytes
        // apart) never matched the 16-byte pacing pairs below. Default: one timestamp per presented frame, so the game
        // keeps 1280x720. XCDE_GAME_DYNRES=1 (or LARECOMP_VK_COUNTER=gpu): real GPU times, as on the Switch.
        const char *dr = getenv("XCDE_GAME_DYNRES");
        int dflt = dr && atoi(dr) != 0 ? 2 : 1;
        counter_mode = e && !strcmp(e, "cpu") ? 0 : e && !strcmp(e, "frozen") ? 1 : e && !strcmp(e, "legacy") ? 3 : e && !strcmp(e, "gpu") ? 2 : dflt;
        if (counter_mode == 2 && !g_vk.props.limits.timestampComputeAndGraphics) counter_mode = 0;
        LOG("[vk] GPU timing counters: %s\n", counter_mode == 1 ? "one per frame (the game keeps its full resolution)" :
            counter_mode == 2 ? "GPU times" : counter_mode == 0 ? "host clock" : "legacy");
    }
    return counter_mode;
}

// ---- frame pacing: the game's own 30 fps mode when we can't hold 60
// The game advances its world one fixed step per frame in its 60 fps mode, and two steps per frame in its 30 fps mode
// (measured: Link walks twice as far per frame there) - so a 60-mode frame that takes 20 ms plays in slow motion, while
// the 30 mode plays at full speed. The game picks its mode from these counters (GPU time per frame), as on the Switch;
// but our frames can be slow for reasons its GPU time doesn't show (command translation, a slower CPU). So each
// presented frame's busy time is measured (present to present, minus the time the presenting thread was blocked in
// kernel waits and sleeps: idle - the game waits for vsync through its own threads); when
// frames don't fit 60 (12 of the last 60 over 16.2 ms), the counters report a frame of at least PACE_SLOW_NS: the game
// takes its 30 fps mode, at full speed. Back to the real times after 2 s with headroom (busy under 13 ms on average,
// at most 2 of the last 60 frames over). The game itself also tries 60 again now and then.
// LARECOMP_PACE=0: off.
#define PACE_SLOW_NS 20000000ull
extern __thread uint64_t g_blocked_ns;  // kernel.c: this thread's time blocked in waits / sleeps
static bool pace_slow;
static uint64_t stat_pace_over;

void vk_pace_frame(void) {
    if (diag_deterministic()) return;  // [XCDE] T029: real-time measurements must not steer the game
    static int on = -1;
    // (only for the game's own 30 fps: with the FPS option above 30 the frame interval is forced every frame, and a
    // "slow" counter would only make the game's internals believe the GPU is slow)
    // [XCDE] live: follows the FPS option (F1) unless LARECOMP_PACE forces it; leaving 30 drops the slow counters
    static int forced = -2;
    if (forced == -2) { const char *e = getenv("LARECOMP_PACE"); forced = e ? atoi(e) != 0 : getenv("XCDE_FPS_INTERVAL") ? 0 : -1; }
    int now_on = forced >= 0 ? forced : g_settings.fps == 30;
    if (on >= 0 && now_on != on && !now_on && pace_slow) { pace_slow = false; LOG("[pace] FPS option above 30: the game's own counters\n"); }
    on = now_on;
    static uint64_t last, last_wait;
    static uint8_t over[60];
    static int idx, nover, calm;
    static double avg;  // busy ms, moving average (~20 frames)
    uint64_t now = plat_now_ns(), w = g_blocked_ns;
    uint64_t p = now - last, wt = w - last_wait;
    bool first = !last;
    last = now, last_wait = w;
    if (first || p > 100000000ull) return;  // (loading, a hitch: not a pace)
    double busy = (p > wt ? p - wt : 0) / 1e6;
    avg = avg ? avg + (busy - avg) * 0.05 : busy;
    static int log = -1;  // LARECOMP_LOG_PACE=1: each frame's period, vsync wait and busy time
    if (log < 0) log = getenv("LARECOMP_LOG_PACE") != NULL;
    if (log) LOG("[pace] period %.2f blocked %.2f busy %.2f ms\n", p / 1e6, wt / 1e6, busy);
    int o = busy > 16.2;
    stat_pace_over += o;
    nover += o - over[idx];
    over[idx] = (uint8_t)o;
    idx = (idx + 1) % 60;
    if (!on) return;  // (measured and counted all the same: LARECOMP_LOG_PACE, the stats)
    if (!pace_slow && nover >= 12) {
        pace_slow = true, calm = 0;
        LOG("[pace] frames don't fit 60 fps (%d of the last 60 over 16.2 ms busy): the game's 30 fps mode\n", nover);
    } else if (pace_slow) {
        // headroom: busy well under a 60 fps frame on average, hardly a frame over (single spikes are normal play)
        calm = avg < 13.0 && nover <= 2 ? calm + 1 : 0;
        if (calm >= 120) {
            pace_slow = false, nover = 0;
            memset(over, 0, sizeof over);
            LOG("[pace] 2 s with headroom: back to the game's own choice\n");
        }
    }
}

// a pair's end counter (the 16 bytes after its start) is at least PACE_SLOW_NS after it while pace_slow
static uint64_t pace_end_counter(const uint64_t *start_entry, const uint64_t *entry, uint64_t value) {
    // [XCDE] test: XCDE_TEST_GPU_SLOW=<factor> scales each counter pair as if the GPU were that much slower (> 1: the
    // game lowers its dynamic resolution, as on slow GPUs - Intel iGPUs - which a fast GPU never shows) or faster
    // (< 1: a slow GPU keeps the full resolution; tells whether a slow GPU's problem comes from the resolution changes)
    static double slow = -1;
    if (slow < 0) slow = getenv("XCDE_TEST_GPU_SLOW") ? atof(getenv("XCDE_TEST_GPU_SLOW")) : 0;
    if (slow > 0 && slow != 1 && start_entry && (const uint8_t *)entry - (const uint8_t *)start_entry == 16 && value > start_entry[1])
        value = start_entry[1] + (uint64_t)((value - start_entry[1]) * slow);
    if (!pace_slow || !start_entry || (const uint8_t *)entry - (const uint8_t *)start_entry != 16) return value;
    uint64_t min = start_entry[1] + ns_to_gpu_ticks(PACE_SLOW_NS);
    return value < min ? min : value;
}

static void cq_resolve(int i) {  // (cq_lock held) submission slot i is done: its counters get their GPU times
    CounterQ *q = &cq[i];
    if (!q->n) return;
    uint64_t t[CQ_MAX];
    if (vkGetQueryPoolResults(g_vk.dev, q->pool, 0, q->n, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
        double per = g_vk.props.limits.timestampPeriod;
        int64_t cand = (int64_t)plat_now_ns() - (int64_t)((double)t[q->n - 1] * per);
        if (!cq_calibrated || cand < cq_offset) cq_offset = cand, cq_calibrated = true;
        static int log = -1;  // LARECOMP_LOG_COUNTER=1: the host (provisional) and GPU times of each counter
        if (log < 0) log = getenv("LARECOMP_LOG_COUNTER") != NULL;
        for (uint32_t k = 0; k < q->n; k++) {
            uint64_t gpu = ns_to_gpu_ticks((uint64_t)((int64_t)((double)t[k] * per) + cq_offset));
            if (log) LOG("[counter] seq %llu #%u at %llx host %.3f gpu %.3f ms\n", (unsigned long long)q->seq, k,
                         (unsigned long long)(uintptr_t)q->out[k], q->out[k][1] * 625.0 / 384 / 1e6, gpu * 625.0 / 384 / 1e6);
            q->out[k][1] = pace_end_counter(k ? q->out[k - 1] : NULL, q->out[k], gpu);
        }
        stat_counters_gpu += q->n;
    }
    q->n = 0;
}

// ---- [XCDE] T139: samples-passed counters (ResetCounter / ReportCounter type 1) as Vulkan occlusion queries.
// XCDE culls field characters and enemies with them (a bounding box drawn between a reset and a report, the count read
// back by the CPU); reported as 0, nobody was drawn in gameplay (T137). The count runs from a reset across draws, and a
// Vulkan query can't outlive its render pass, so each pass while counting holds one query (a "segment"); a report
// sums the segments since the reset. Resolved like the timing counters once the submission is done (the game waits
// on its fence before reading); until then - and when the segments can't be told (pool full, a reset in an earlier
// submission) - the counter says "visible". Deterministic mode (T029): always "visible" (GPU results must not steer
// the game); XCDE_OCCLUSION=0: always "visible" too.
#define OQ_MAX 4096
#define OQ_REPORTS 1024
#define OQ_VISIBLE (1ull << 20)
typedef struct { uint64_t *out; uint32_t from, to; } OccRep;
typedef struct { VkQueryPool pool; uint32_t n, nrep; uint64_t seq; OccRep rep[OQ_REPORTS]; } OccQ;
static OccQ oq[SUBS];
static bool oq_counting;  // a samples counter was reset in this submission (counting continues past reports)
static bool oq_skipped;   // a draw was skipped while counting (leave the report OQ_VISIBLE instead of 0)
static int oq_open = -1;  // the query open in the current render pass
static int oq_slot = -1;  // submission slot of the reset
static uint64_t oq_seq;   // submission sequence of the reset (prevents ring-slot wraparound aliasing)
static uint32_t oq_from;  // its first segment
static uint64_t stat_occ_reports, stat_occ_hidden;

static bool oq_enabled(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("XCDE_OCCLUSION");
        if (g_settings.occlusion == OCCL_ON) on = true;
        else if (g_settings.occlusion == OCCL_OFF) on = false;  // the manifest toggle (xcde.ini / the GPU menu) wins
        else if (e && *e) {
            on = atoi(e) != 0;  // (diagnostics: XCDE_OCCLUSION only speaks when the toggle is on Automatic)
        } else if (diag_deterministic()) {
            on = false;  // (T029: GPU results must not steer the game; captures stay comparable)
        } else {
            on = true;
        }
    }
    return on;
}

static void oq_begin(VkCommandBuffer cb) {  // (in a render pass, counting) open this pass's segment
    OccQ *q = &oq[cur_sub];
    if (oq_open >= 0 || !q->pool || q->n >= OQ_MAX) return;
    vkCmdBeginQuery(cb, q->pool, q->n, 0);
    oq_open = (int)q->n++;
}
static void oq_end(VkCommandBuffer cb) {  // (before the render pass ends)
    if (oq_open < 0) return;
    vkCmdEndQuery(cb, oq[cur_sub].pool, (uint32_t)oq_open);
    oq_open = -1;
}

static void oq_resolve(int i) {  // (cq_lock held) slot i is done: each report gets the sum of its segments
    OccQ *q = &oq[i];
    static uint64_t r[OQ_MAX];
    if (q->nrep && q->n && vkGetQueryPoolResults(g_vk.dev, q->pool, 0, q->n, sizeof(uint64_t) * q->n, r, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
        for (uint32_t k = 0; k < q->nrep; k++) {
            if (!q->rep[k].out || q->rep[k].from >= q->rep[k].to) continue;
            uint64_t sum = 0;
            for (uint32_t s = q->rep[k].from; s < q->rep[k].to; s++) sum += r[s];
            q->rep[k].out[0] = sum;
            stat_occ_hidden += !sum;
        }
        stat_occ_reports += q->nrep;
    }
    q->nrep = q->n = 0;
}

// ---- [XCDE] T143: XCDE_CHECK_EQ=1 - automatic detector for the black-grass class of bug (T134): a draw testing depth
// EQUAL against a pre-pass draws nothing when the two disagree. Each such draw gets an occlusion query (only when the
// game's own occlusion queries are off: deterministic runs); programs whose EQUAL draws never pass a sample are
// logged as "[check-eq]" with the frame. (Some may be legitimately hidden: a program seen in many frames with zero
// samples every time is the signal.)
#define CK_MAX 4096
#define CK_PROGS 1024
typedef struct { VkQueryPool pool; uint32_t n; uint64_t seq; uint16_t prog[CK_MAX]; } CheckQ;
static CheckQ ckq[SUBS];
static struct { uint64_t vs, fs, draws, zero, frames_seen, last_frame; bool told; } ck_prog[CK_PROGS];
static int ck_nprog;
static bool oq_enabled(void);
static bool ck_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("XCDE_CHECK_EQ") && !oq_enabled();
    return on;
}
static void ck_resolve(int i) {  // (cq_lock held)
    CheckQ *q = &ckq[i];
    static uint64_t r[CK_MAX];
    extern uint64_t vk_frame_counter(void);
    if (q->n && vkGetQueryPoolResults(g_vk.dev, q->pool, 0, q->n, sizeof(uint64_t) * q->n, r, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
        for (uint32_t k = 0; k < q->n; k++) {
            typeof(ck_prog[0]) *p = &ck_prog[q->prog[k]];
            p->draws++;
            p->zero += !r[k];
            if (p->last_frame != vk_frame_counter()) { p->last_frame = vk_frame_counter(); p->frames_seen++; }
            if (!p->told && p->frames_seen >= 30 && p->zero == p->draws) {
                p->told = true;
                LOG("[check-eq] frame %llu: program vs %llx fs %llx - %llu EQUAL depth draws over %llu frames, none drew a pixel\n",
                    (unsigned long long)vk_frame_counter(), (unsigned long long)p->vs, (unsigned long long)p->fs,
                    (unsigned long long)p->draws, (unsigned long long)p->frames_seen);
            }
        }
    q->n = 0;
}

static void cq_resolve_done(uint64_t done) {  // every slot whose submission is done
    pthread_mutex_lock(&cq_lock);
    for (int i = 0; i < SUBS; i++) if (cq[i].n && cq[i].seq <= done) cq_resolve(i);
    for (int i = 0; i < SUBS; i++) if (oq[i].nrep && oq[i].seq <= done) oq_resolve(i);
    for (int i = 0; i < SUBS; i++) if (ckq[i].n && ckq[i].seq <= done) ck_resolve(i);
    pthread_mutex_unlock(&cq_lock);
}

static Sub *sub(void) {
    Sub *s = &subs[cur_sub];
    if (s->seq != submit_seq + 1) {  // slot reused: its previous submission must be done
        wait_why = "ring slot";
        vk_wait_seq(s->seq);
        cq_resolve_done(s->seq);
        resolve_gpu_time(s,cur_sub);
        for (int i = 0; i < s->npools; i++) vkResetDescriptorPool(g_vk.dev, s->pools[i], 0);
        s->cur_pool = 0;
        s->seq = submit_seq + 1;
        s->main_begun = s->upload_begun = s->upload_ts = false;
        s->skin_open = s->skin_dyn = false;
        s->cull_unknown_write = false;
        s->cull_writes = s->cull_jobs = s->cull_meshes = s->cull_vertices = 0;
        s->geometry_source = VK_NULL_HANDLE;
        s->geometry_used = s->geometry_copies = 0;
    }
    return s;
}

static void begin_cb(VkCommandBuffer *cb, bool *begun) {
    if (*begun) return;
    if (!*cb) {
        VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = g_vk.pool,
                                          .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        vkq_drain();  // [XCDE] the command pool is also used by the recording worker
        VK_CHECK(vkAllocateCommandBuffers(g_vk.dev, &ai, cb));
    }
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK_CHECK(vkBeginCommandBuffer(*cb, &bi));
    *begun = true;
}

void vk_external_state_changed(void) { ss_forget(); dyn_defaults(vk_cmd()); }

#define gp_mark vk_gp_mark
VkCommandBuffer vk_cmd(void) {
    Sub *s = sub();
    if (!s->main_begun) {
        begin_cb(&s->main, &s->main_begun);
        ss_forget();  // (a new command buffer starts with no state)
        // [XCDE] T240: every dynamic state the pipelines declare gets a defined value up front - draws with the stencil
        // test off never set the stencil op / masks, and a buffer without a pipeline clear left them unset.
        // NVIDIA tolerates it; on a Steam Deck the same pattern hung the GPU (PokeZ-ARecomp 13b5280).
        dyn_defaults(s->main);
        if (vk_counter_mode() == 2) {  // this slot's timing counter queries (reset outside any render pass)
            CounterQ *q = &cq[cur_sub];
            if (!q->pool) {
                VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP,
                                            .queryCount = CQ_MAX};
                if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &q->pool) != VK_SUCCESS) q->pool = VK_NULL_HANDLE;
            }
            pthread_mutex_lock(&cq_lock);
            q->n = 0;  // (resolved when the slot was freed: sub())
            q->seq = s->seq;
            pthread_mutex_unlock(&cq_lock);
            if (q->pool) vkCmdResetQueryPool(s->main, q->pool, 0, CQ_MAX);
        }
        if (oq_enabled()) {  // [XCDE] T139: this slot's occlusion queries
            OccQ *q = &oq[cur_sub];
            if (!q->pool) {
                VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_OCCLUSION,
                                            .queryCount = OQ_MAX};
                if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &q->pool) != VK_SUCCESS) q->pool = VK_NULL_HANDLE;
            }
            pthread_mutex_lock(&cq_lock);
            q->n = q->nrep = 0;  // (resolved when the slot was freed: sub())
            q->seq = s->seq;
            pthread_mutex_unlock(&cq_lock);
            if (q->pool) vkCmdResetQueryPool(s->main, q->pool, 0, OQ_MAX);
        }
        if (ck_on()) {  // [XCDE] T143: this slot's EQUAL-draw checks
            CheckQ *q = &ckq[cur_sub];
            if (!q->pool) {
                VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_OCCLUSION,
                                            .queryCount = CK_MAX};
                if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &q->pool) != VK_SUCCESS) q->pool = VK_NULL_HANDLE;
            }
            pthread_mutex_lock(&cq_lock);
            q->n = 0;
            q->seq = s->seq;
            pthread_mutex_unlock(&cq_lock);
            if (q->pool) vkCmdResetQueryPool(s->main, q->pool, 0, CK_MAX);
        }
        gp_mark(s->main, "(submission start; includes GPU idle before it)");
        if (prof_qp && gpu_timing_wanted()) {
            vkCmdResetQueryPool(s->main, prof_qp, (uint32_t)cur_sub * 4, 2);
            vkCmdWriteTimestamp2(s->main, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, prof_qp, (uint32_t)cur_sub * 4);
            s->gpu_frame=renderer_present_count();
            s->ts = true;
        }
    }
    return s->main;
}

static bool gw_recording;  // [XCDE] T-SKIN-HOIST: a hoisted writer is being recorded into the upload buffer
static void gw_close(Sub *s) {  // (the writers' attachment-less rendering ends before any other upload command)
    if (s->skin_open) { vkCmdEndRendering(s->upload); s->skin_open = false; }
}
VkCommandBuffer vk_upload_cmd(void) {
    Sub *s = sub();
    if (!gw_recording) gw_close(s);
    if (!s->upload_begun) {
        begin_cb(&s->upload, &s->upload_begun);
        if (prof_qp && gpu_timing_wanted()) {
            vkCmdResetQueryPool(s->upload,prof_qp,(uint32_t)cur_sub*4+2,2);
            vkCmdWriteTimestamp2(s->upload,VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT,prof_qp,(uint32_t)cur_sub*4+2);
            s->upload_ts=true;
        }
        // after everything submitted before it: a submission's commands may start while the previous one's still run,
        // and these copies overwrite what those may read (textures being replaced, vertex cache pages)
        vk_full_barrier(s->upload);
    }
    return s->upload;
}

void vk_full_barrier(VkCommandBuffer cb) {
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
}

static void ring_retire(void);
void vc_flush(void);
static void record_cull_geometry(Sub *s);

// ---- LARECOMP_GPUPROF_AT=<frame>: GPU time per pass / dispatch / copy of that frame, logged as "[gpuprof]".
// A timestamp (ALL_COMMANDS: after everything before it) at each mark; a row covers work until the next mark.
bool g_gpuprof_frame;
static VkQueryPool gp_qp;
static int gp_n;
static char gp_label[1024][192];
static uint32_t gp_draws[1024];
// LARECOMP_VK_DEVLOST_TRACE=1: the last 64 GPU operations, dumped on device loss (with LARECOMP_SYNC_SUBMIT=1 the
// dump ends with the command list that faulted).
static char dl_ring[64][128];
static unsigned dl_n;
static int dl_on = -1;
static void dl_note(const char *fmt, ...) {
    if (dl_on < 0) dl_on = getenv("LARECOMP_VK_DEVLOST_TRACE") ? atoi(getenv("LARECOMP_VK_DEVLOST_TRACE")) : 0;
    if (!dl_on) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(dl_ring[dl_n++ & 63], sizeof dl_ring[0], fmt, ap);
    va_end(ap);
}
void vk_dl_note_upload(void *img, uint32_t w, uint32_t h, uint32_t lv) { dl_note("  upload %p %ux%u lv%u", img, w, h, lv); }
void vk_devlost_dump(void) {
    if (!dl_on) return;
    LOG("[vk] last GPU operations before the device loss (oldest first):\n");
    for (unsigned i = dl_n > 64 ? dl_n - 64 : 0; i < dl_n; i++) LOG("[vk]   %s\n", dl_ring[i & 63]);
}
void vk_gp_mark(VkCommandBuffer cb, const char *fmt, ...) {
    if (!g_gpuprof_frame || gp_n >= 1023) return;
    if (!gp_qp) {
        VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 1024};
        if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &gp_qp) != VK_SUCCESS) { g_gpuprof_frame = false; return; }
    }
    if (!gp_n) vkCmdResetQueryPool(cb, gp_qp, 0, 1024);
    vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, gp_qp, (uint32_t)gp_n);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(gp_label[gp_n], sizeof gp_label[0], fmt, ap);
    va_end(ap);
    gp_draws[gp_n] = 0;
    gp_n++;
}
void renderer_flush(void);
void vk_gpuprof_report(uint64_t frame) {
    if (!gp_n) return;
    renderer_flush();
    uint64_t done = vk_completed_seq();
    for (int i = 0; i < SUBS; i++) if (subs[i].ts && subs[i].seq <= done) resolve_gpu_time(&subs[i], i);
    unsigned slot = (unsigned)(frame % 32);
    double nat_ms = (gpu_frames[slot].tag == frame + 1) ? gpu_frames[slot].ns / 1e6 : -1.0;
    double up_ms = (gpu_frames[slot].tag == frame + 1) ? gpu_frames[slot].upload_ns / 1e6 : -1.0;
    uint64_t t[1024];
    if (vkGetQueryPoolResults(g_vk.dev, gp_qp, 0, (uint32_t)gp_n, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
        double per = g_vk.props.limits.timestampPeriod / 1e6, total = (t[gp_n - 1] - t[0]) * per;
        LOG("[gpuprof] frame %llu: %d marks, %.2f ms first to last (native_gpu=%.2f ms, upload=%.2f ms) (rows: the work after each mark, until the next)\n",
            (unsigned long long)frame, gp_n, total, nat_ms, up_ms);
        for (int i = 0; i + 1 < gp_n; i++) {
            double ms = (t[i + 1] - t[i]) * per;
            LOG("[gpuprof] %6.3f ms %5.1f%%  %s%s", ms, 100 * ms / (total > 0 ? total : 1), gp_label[i], gp_draws[i] ? "" : "\n");
            if (gp_draws[i]) LOG(", %u draws\n", gp_draws[i]);
        }
    }
    gp_n = 0;
}

static void cull_phase_barrier(VkCommandBuffer cb) {
    VkMemoryBarrier2 barrier = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, .dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT};
    VkDependencyInfo dep = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &barrier};
    vkCmdPipelineBarrier2(cb, &dep);
}

static void record_cull_jobs(Sub *s) {
    if (!s->cull_jobs) return;
    VkCommandBuffer cb = vk_upload_cmd();
    for (uint32_t i = 0; i < s->cull_meshes; i++) {
        const VkDescriptorBufferInfo *bounds = &s->meshes[i].bounds;
        vkCmdFillBuffer(cb, bounds->buffer, bounds->offset, bounds->range, 0);
    }
    vk_full_barrier(cb);  // Earlier uploads and bound resets precede compute.
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cull_pipeline);
    uint32_t phase = 0;
    vkCmdPushConstants(cb, cull_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof phase, &phase);
    for (uint32_t i = 0; i < s->cull_meshes; i++) {
        const CullMesh *mesh = &s->meshes[i];
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cull_layout, 0, 1, &mesh->set, 0, NULL);
        vkCmdDispatch(cb, mesh->groups, 1, 1);
    }
    cull_phase_barrier(cb);
    phase = 1;
    vkCmdPushConstants(cb, cull_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof phase, &phase);
    for (uint32_t i = 0; i < s->cull_jobs; i++) {
        const CullJob *job = &s->cull[i];
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cull_layout, 0, 1, &job->set, 0, NULL);
        vkCmdDispatch(cb, job->draw_count, 1, 1);
    }
    cull_phase_barrier(cb);
    phase = 2;
    vkCmdPushConstants(cb, cull_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof phase, &phase);
    for (uint32_t i = 0; i < s->cull_jobs; i++) {
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cull_layout, 0, 1, &s->cull[i].set, 0, NULL);
        vkCmdDispatch(cb, 1, 1, 1);
    }
    // vk_submit_extra's upload barrier makes the indirect records visible to main.
}

// Submit the pending work (if any). wait/signal: binary semaphores for presentation (may be null).
void vk_submit_extra(VkSemaphore wait, VkSemaphore signal, VkCommandBuffer extra) {
    (void)extra;
    flush_pending_clear();
    vk_end_pass();
    // Do not reclaim (and potentially wait on) a slot left by an older
    // submission when there is no work for the current generation.
    const Sub *pending = &subs[cur_sub];
    bool has_work = pending->seq == submit_seq + 1 && (pending->main_begun || pending->upload_begun);
    if (!wait && !signal && !has_work) return;
    Sub *s = sub();
    gw_close(s);
    VkCommandBufferSubmitInfo cbs[2];
    int n = 0;
    vc_flush();
    record_cull_geometry(s);
    record_cull_jobs(s);
    ring_flush(submit_seq + 1);
    if (s->upload_begun) {
        vk_full_barrier(s->upload);  // uploads complete before anything in the main buffer reads them
        if (s->upload_ts) vkCmdWriteTimestamp2(s->upload,VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,prof_qp,(uint32_t)cur_sub*4+3);
        VK_CHECK(vkEndCommandBuffer(s->upload));
        cbs[n++] = (VkCommandBufferSubmitInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = s->upload};
    }
    vk_cmd();  // (an empty main buffer still carries the semaphores)
    if (s->ts) vkCmdWriteTimestamp2(s->main, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, prof_qp, (uint32_t)cur_sub * 4 + 1);
    // T252: make shader/transfer writes visible to the host after the timeline wait.
    // [PERF-V5] was unconditional on every submit (a full ALL_COMMANDS -> HOST flush); now only when this submission has host reads.
    if (atomic_exchange(&host_read_pending, false)) {
        VkMemoryBarrier2 host_read = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
        VkDependencyInfo host_dep = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &host_read};
        vkCmdPipelineBarrier2(s->main, &host_dep);
    }
    VK_CHECK(vkEndCommandBuffer(s->main));
    cbs[n++] = (VkCommandBufferSubmitInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = s->main};
    VkSemaphoreSubmitInfo sig[2] = {{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = g_vk.timeline,
                                     .value = submit_seq + 1, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT},
                                    {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = signal,
                                     .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT}};
    VkSemaphoreSubmitInfo wt = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = wait,
                                .stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT};
    VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .commandBufferInfoCount = (uint32_t)n, .pCommandBufferInfos = cbs,
                        .signalSemaphoreInfoCount = signal ? 2 : 1, .pSignalSemaphoreInfos = sig,
                        .waitSemaphoreInfoCount = wait ? 1 : 0, .pWaitSemaphoreInfos = &wt};
    {
        PROF_T0();
        dl_note("submit %llu", (unsigned long long)submit_seq + 1);
        vkq_drain();  // [XCDE] every queued command recorded before submission
        if (vk_tl_on()) {  // [XCDE] XCDE_FRAME_TL
            pthread_mutex_lock(&tl_lock);
            s->tl_frame = s->ts ? (tl_rq_worker ? tl_job : tl_game) : 0;
            pthread_mutex_unlock(&tl_lock);
            vk_tl_event(TL_VSUB, s->tl_frame ? s->tl_frame : (tl_rq_worker ? tl_job : vk_tl_frame()));
        }
        VkResult sr = vkQueueSubmit2(g_vk.queue, 1, &si, VK_NULL_HANDLE);
        if (sr == VK_ERROR_DEVICE_LOST) vk_devlost_dump();
        VK_CHECK(sr);
        PROF_ADD(prof_submit);
    }
    pthread_mutex_lock(&seq_lock);  // (sequence and ring slot published together: renderer_fence_seq reads both)
    submit_seq++;
    cur_sub = (cur_sub + 1) % SUBS;
    pthread_mutex_unlock(&seq_lock);
    cw_note_submit(submit_seq);
    oq_counting = false;
    oq_skipped = false;
    oq_slot = -1;
    oq_seq = 0;
    stat_flushes++;
    cum_submits++;
    ring_retire();
    vk_collect_dead();
}

void renderer_submit(void) { vk_submit_extra(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE); }

void renderer_flush(void) {
    renderer_submit();
    if (!wait_why) wait_why = "flush";
    vk_wait_seq(submit_seq);
}

void renderer_sync(void) {
    pthread_mutex_lock(&seq_lock);
    uint64_t s = submit_seq;
    pthread_mutex_unlock(&seq_lock);
    wait_why = "QueueFinish / sync all";
    vk_wait_seq(s);
}

uint64_t renderer_fence_seq(void) {
    pthread_mutex_lock(&seq_lock);
    // [XCDE] T128 (upstream LASRecomp #108, hjqcan): the slot after a submission keeps its previous generation's
    // begun flags until sub() resets it - only a slot that belongs to the next submission counts as pending work
    const Sub *s = &subs[cur_sub];
    uint64_t q = submit_seq + (s->seq == submit_seq + 1 && (s->main_begun || s->upload_begun) ? 1 : 0);
    pthread_mutex_unlock(&seq_lock);
    return q;
}

void renderer_wait_seq(uint64_t seq) {
    if (!seq) return;
    pthread_mutex_lock(&seq_lock);
    uint64_t s = submit_seq;
    pthread_mutex_unlock(&seq_lock);
    wait_why = seq > s ? "SyncWait (fence not submitted yet)" : "SyncWait";
    static int lg = -1;  // (diagnostics) XCDE_LOG_SYNCWAIT=1: which submission the game waits for, against the newest, every 60th
    if (lg < 0) lg = getenv("XCDE_LOG_SYNCWAIT") != NULL;
    uint64_t t0 = lg ? plat_now_ns() : 0, done0 = lg ? vk_completed_seq() : 0;
    vk_wait_seq(seq > s ? s : seq);  // not submitted yet (other thread): everything submitted so far
    if (lg) {
        static uint64_t n, sum_ns, behind;
        sum_ns += plat_now_ns() - t0; behind += s - (seq > s ? s : seq); n++;
        if (n % 60 == 0) {
            LOG("[syncwait] waits for submission %llu, newest %llu (%llu behind), done before %llu; last 60: avg %.2f ms, avg %.1f behind\n",
                (unsigned long long)seq, (unsigned long long)s, (unsigned long long)(s - (seq > s ? s : seq)), (unsigned long long)done0,
                sum_ns / 60 / 1e6, behind / 60.0);
            sum_ns = behind = 0;
        }
    }
}

VkDescriptorSet vk_alloc_set(VkDescriptorSetLayout layout) {
    Sub *s = sub();
    for (;;) {
        if (s->cur_pool == s->npools) {
            if (s->npools == 16) FATAL("descriptor pools exhausted\n");
            VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 32768}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4096},
                                            {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 32768},
                                            {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1024}, {VK_DESCRIPTOR_TYPE_SAMPLER, 1024},
                                            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1024}};  // [XCDE] storage images (SULD/SUST)
            VkDescriptorPoolCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 8192,
                                             .poolSizeCount = 6, .pPoolSizes = sizes};
            VK_CHECK(vkCreateDescriptorPool(g_vk.dev, &ci, NULL, &s->pools[s->npools++]));
        }
        VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                          .descriptorPool = s->pools[s->cur_pool], .descriptorSetCount = 1, .pSetLayouts = &layout};
        VkDescriptorSet set;
        VkResult r = vkAllocateDescriptorSets(g_vk.dev, &ai, &set);
        if (r == VK_SUCCESS) return set;
        s->cur_pool++;
    }
}

// ================================================================== transient memory ring
// 64 MB host-visible chunks (device-local when the GPU exposes resizable BAR); a chunk is reused once every
// submission that allocated from it has completed.
#define CHUNK_SIZE (64ull << 20)
typedef struct { VkBuffer buf; VmaAllocation mem; uint8_t *ptr; uint64_t size, used, seq; } Chunk;
static Chunk *chunks;
static int nchunks, active = -1;
static _Thread_local VmaAllocation readback_allocation;
static _Thread_local uint64_t readback_seq;
static void ring_flush(uint64_t pending) {
    for (int i = 0; i < nchunks; ++i)
        if (chunks[i].seq == pending && chunks[i].used)
            VK_CHECK(vmaFlushAllocation(g_vk.vma, chunks[i].mem, 0, chunks[i].used));
}
static void readback_sync(uint64_t completed) {
    if (readback_allocation && readback_seq && readback_seq <= completed) {
        VK_CHECK(vmaInvalidateAllocation(g_vk.vma, readback_allocation, 0, VK_WHOLE_SIZE));
        readback_seq = 0;
    }
}
static int ring_chunks(void) { return nchunks; }

static int new_chunk(uint64_t size) {
    Chunk *expanded = realloc(chunks, (nchunks + 1) * sizeof *chunks);
    if (!expanded) FATAL("[vk] cannot grow transient allocation tracking\n");
    chunks = expanded;
    Chunk *c = &chunks[nchunks];
    memset(c, 0, sizeof *c);
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                             .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                      VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    if (getenv("LARECOMP_VK_RING_SYSMEM")) ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;  // (test: a GPU without resizable BAR)
    VmaAllocationInfo info;
    uint64_t t0 = SDL_GetTicksNS();
    VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &c->buf, &c->mem, &info));
    c->ptr = info.pMappedData;
    c->size = size;
    LOG("[vk] transient chunk %d: %llu MB in %.1f ms\n", nchunks, (unsigned long long)(size >> 20), (SDL_GetTicksNS() - t0) / 1e6);
    if (!nchunks || instance_audit) {  // where the ring lives: device-local (resizable BAR) or system memory read across PCIe
        VkMemoryPropertyFlags f;
        vmaGetMemoryTypeProperties(g_vk.vma, info.memoryType, &f);
        LOG("[vk] transient ring: memory type %u (%s%s%s)\n", info.memoryType, f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ? "device-local " : "system memory ",
            f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT ? "host-visible " : "", f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT ? "cached" : "");
    }
    return nchunks++;
}

static void ring_retire(void) {}  // chunks are recycled lazily in vk_transient

VkSpan vk_transient(uint64_t size, uint64_t align) {
    if (align < 16) align = 16;
    uint64_t pending = vk_pending_seq();
    if (active >= 0) {
        Chunk *c = &chunks[active];
        uint64_t off = (c->used + align - 1) & ~(align - 1);
        if (off + size <= c->size) {
            c->used = off + size;
            c->seq = pending;
            stat_upload_bytes += size; hc_upload += size;
            return (VkSpan){c->buf, off, c->ptr + off};
        }
    }
    uint64_t done = vk_completed_seq();
    int pick = -1;
    for (int i = 0; i < nchunks; i++)
        if (i != active && chunks[i].seq <= done && chunks[i].size >= size) { pick = i; break; }
    if (pick < 0) pick = new_chunk(size > CHUNK_SIZE ? size : CHUNK_SIZE);
    active = pick;
    chunks[pick].used = size;
    chunks[pick].seq = pending;
    stat_upload_bytes += size; hc_upload += size;
    return (VkSpan){chunks[pick].buf, 0, chunks[pick].ptr};
}

// GPU -> CPU copies: the ring is write-combined (often device-local over the BAR), where CPU reads crawl (a
// 1280x720 screenshot took 7 s). Readbacks use one host-cached buffer instead. Every user waits for the GPU and
// reads the data before the next readback (render thread), so a single grow-only buffer suffices.
VkSpan vk_readback(uint64_t size) {
    static VkBuffer buf;
    static VmaAllocation mem;
    static uint8_t *ptr;
    static uint64_t cap;
    if (size > cap) {
        if (buf) { vk_wait_seq(submit_seq); vmaDestroyBuffer(g_vk.vma, buf, mem); }
        cap = (size + (16 << 20) - 1) & ~((16ull << 20) - 1);
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = cap, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &buf, &mem, &info));
        ptr = info.pMappedData;
    }
    readback_allocation = mem; readback_seq = vk_pending_seq();
    atomic_store(&host_read_pending, true);
    return (VkSpan){buf, 0, ptr};
}

VkSpan vk_transient_copy(const void *data, uint64_t size, uint64_t align) {
    VkSpan s = vk_transient(size ? size : 16, align);
    if (size) memcpy(s.ptr, data, size);
    return s;
}

// Per-draw constants that usually repeat the previous draw's (scale table, tint, driver constants): reuse that copy
// while it's identical, within one submission. slot: one per kind of data.
enum { DEDUPE_RSCALE_V, DEDUPE_RSCALE_F, DEDUPE_TINT, DEDUPE_DRV_V, DEDUPE_DRV_F, DEDUPE_DRV_C, DEDUPE_SLOTS };
static VkSpan copy_dedupe_prefix(int slot, const void *data, uint64_t cmp_size, uint64_t alloc_size, uint64_t align) {
    static struct { uint64_t seq, cmp_size, alloc_size; uint8_t data[0x1000]; VkSpan span; } last[DEDUPE_SLOTS];
    uint64_t seq = vk_pending_seq();
    if (alloc_size > sizeof last[0].data) {
        static int warned;
        if (!warned++) LOG("[vk] copy_dedupe bypassed: %llu bytes > %zu (slot %d)\n",
                           (unsigned long long)alloc_size, sizeof last[0].data, slot);
        return vk_transient_copy(data, alloc_size, align);
    }
    if (last[slot].seq == seq && last[slot].cmp_size == cmp_size && last[slot].alloc_size == alloc_size &&
        !memcmp(last[slot].data, data, cmp_size))
        return last[slot].span;
    VkSpan s = vk_transient(alloc_size, align);
    memcpy(s.ptr, data, cmp_size);
    if (alloc_size > cmp_size) memset((uint8_t *)s.ptr + cmp_size, 0, alloc_size - cmp_size);
    last[slot].seq = seq; last[slot].cmp_size = cmp_size; last[slot].alloc_size = alloc_size;
    memcpy(last[slot].data, data, cmp_size); last[slot].span = s;
    return s;
}
static VkSpan copy_dedupe(int slot, const void *data, uint64_t size, uint64_t align) {
    return copy_dedupe_prefix(slot, data, size, size, align);
}

// [XCDE] T240 XCDE_WATCH_MEM=<hex addr>:<hex size>: GPU commands writing into that guest range are logged (inline
// uniform updates, buffer copies), and device.c logs its first words at each present (who wrote a stale constant buffer)
static uint64_t wm_addr, wm_size;
static void watch_mem_note(const char *what, uint64_t dst, uint64_t n) {
    static int init;
    if (!init) { init = 1; const char *e = getenv("XCDE_WATCH_MEM"); if (e) sscanf(e, "%llx:%llx", (unsigned long long *)&wm_addr, (unsigned long long *)&wm_size); }
    if (!wm_size || dst >= wm_addr + wm_size || dst + n <= wm_addr) return;
    extern uint64_t vk_frame_counter(void);
    LOG("[watchmem] frame %llu: %s writes %llx +%llx%c", (unsigned long long)vk_frame_counter(), what, (unsigned long long)dst, (unsigned long long)n, 10);
}
// Guest memory copied once per submission: draws binding the same range share the copy.
#define GCOPY_TAB 4096
static struct { uint64_t addr, size, seq; VkSpan span; } gcopy[GCOPY_TAB];
static uint64_t gcopy_gen;  // bumped to drop every shared copy (guest memory written mid-list)
static void guest_copy_flush(void) { gcopy_gen++; }
static VkSpan guest_copy(uint64_t addr, uint64_t size) {
    uint64_t seq = vk_pending_seq() + (gcopy_gen << 40), h = (addr * 0x9E3779B97F4A7C15ull) ^ (size * 0xC2B2AE3D27D4EB4Full);
    uint32_t slot = (uint32_t)(h ^ (h >> 32)) & (GCOPY_TAB - 1);
    if (gcopy[slot].seq == seq && gcopy[slot].addr == addr && gcopy[slot].size == size) return gcopy[slot].span;
    VkSpan s = vk_transient_copy((const void *)(uintptr_t)addr, size, 256);
    gcopy[slot].addr = addr; gcopy[slot].size = size; gcopy[slot].seq = seq; gcopy[slot].span = s;
    return s;
}

// ================================================================== worker threads (shader / pipeline builds)
// First-use compiles run off the render thread; draws needing them are skipped until ready (as on Metal).
// LARECOMP_SYNC_SHADERS=1 builds on first use, blocking (deterministic tests).
typedef struct Job { void (*fn)(void *); void *arg; struct Job *next; } Job;
static Job *jobs_head, *jobs_tail;
static Job *ljobs_head, *ljobs_tail;  // [XCDE] T188: low-priority jobs (optimized pipelines replacing fast-linked ones)
static pthread_mutex_t jobs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t jobs_cond = PTHREAD_COND_INITIALIZER;

// [XCDE] shader / pipeline build threads get a large stack: deep compiler recursion (a driver compile inside a pipeline build)
// can overflow the default 1 MB Windows thread stack. (Idea from WindowSmash's notes: its workers use 64 MiB stacks.)
// [XCDE] On Windows an explicit pthread stack size is committed memory: those threads take the executable's default
// stack instead, a 256 MB reservation committed on use (scripts/link_gfx.sh -Wl,--stack; see thread_start in kernel.c).
static int big_stack_thread(pthread_t *t, void *(*fn)(void *)) {
    pthread_attr_t at;
    pthread_attr_init(&at);
#ifndef _WIN32
    pthread_attr_setstacksize(&at, 64ull << 20);
#endif
    int r = pthread_create(t, &at, fn, NULL);
    pthread_attr_destroy(&at);
    return r;
}

// [XCDE] T240: build work not done yet (vk_prewarm_hold): normal jobs queued / running, translations queued / running
static _Atomic int g_jobs_queued, g_jobs_busy, g_xlat_queued;
static bool compile_jobs_pending(void) {
    return atomic_load(&g_jobs_queued)>0 || atomic_load(&g_jobs_busy)>0 || atomic_load(&g_xlat_queued)>0;
}
static pthread_mutex_t build_done_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t build_done_cv = PTHREAD_COND_INITIALIZER;
static _Atomic int g_build_waiters;
static inline void build_done_notify(void) {
    if (__builtin_expect(atomic_load_explicit(&g_build_waiters, memory_order_acquire) > 0, 0)) {
        pthread_mutex_lock(&build_done_mu);
        pthread_cond_broadcast(&build_done_cv);
        pthread_mutex_unlock(&build_done_mu);
    }
}
static void *worker(void *a) {
    (void)a;
    { extern void plat_thread_name(const char *), plat_thread_background(void); plat_thread_name("shader worker"); plat_thread_background(); }
    for (;;) {
        pthread_mutex_lock(&jobs_lock);
        while (!jobs_head && !ljobs_head) pthread_cond_wait(&jobs_cond, &jobs_lock);
        Job *j;
        bool normal = jobs_head != NULL;
        if (jobs_head) {
            j = jobs_head;
            jobs_head = j->next;
            if (!jobs_head) jobs_tail = NULL;
        } else {  // [XCDE] T188: background work only when nothing else waits
            j = ljobs_head;
            ljobs_head = j->next;
            if (!ljobs_head) ljobs_tail = NULL;
        }
        if (normal) atomic_fetch_add(&g_jobs_busy, 1), atomic_fetch_sub(&g_jobs_queued, 1);
        pthread_mutex_unlock(&jobs_lock);
        j->fn(j->arg);
        if (normal) atomic_fetch_sub(&g_jobs_busy, 1);
        free(j);
        build_done_notify();
    }
    return NULL;
}

static bool sync_shaders(void) {
    static int v = -1;
    if (v < 0) v = getenv("LARECOMP_SYNC_SHADERS") != NULL || diag_deterministic();  // [XCDE] T029: builds on first use
    return v;
}

// Shader translation: one dedicated thread (translating on the game thread cost up to ~90 ms per frame on entering an
// area) and compiles on the workers. The precompile (T187) is the exception: its workers translate their own programs
// in place, because [XCDE] T281 made the translator re-entrant (translate.c's scratch rings are thread-local, and so
// is the guest-heap range): they skip translate_lock through tl_inline_jobs.
static pthread_mutex_t translate_lock = PTHREAD_MUTEX_INITIALIZER;  // (compute shaders translate on the game thread)
// [XCDE] A thread that needs a translation now (a draw waiting for its program, a compute dispatch) goes before the
// translator thread's queue. The lock isn't fair: on entering an area the game registers hundreds of programs, the
// translator thread translates their variants back to back (T163 prewarm, ~0.1-0.5 ms each) and re-took the lock
// each time before the waiting draw got it - measured 98 ms waits for the lock with 0.1 ms of translation of its own
// (frame drops to ~50 fps when entering a new part of Colony 9). The translator now lets urgent callers in first.
static _Atomic int xlat_urgent;
static pthread_mutex_t xlat_urg_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t xlat_urg_cv = PTHREAD_COND_INITIALIZER;
static _Thread_local bool tl_translator;
static __thread bool tl_inline_jobs;  // [XCDE] T187: this thread runs its jobs itself (precompilation threads)
static void xlat_lock(void) {
    if (tl_inline_jobs) return;  // [XCDE] T281: a precompile worker: its own translation, no shared scratch state
    if (tl_translator) {
        if (__builtin_expect(atomic_load_explicit(&xlat_urgent, memory_order_acquire) != 0, 0)) {
            pthread_mutex_lock(&xlat_urg_mu);
            while (atomic_load_explicit(&xlat_urgent, memory_order_acquire) != 0)
                pthread_cond_wait(&xlat_urg_cv, &xlat_urg_mu);
            pthread_mutex_unlock(&xlat_urg_mu);
        }
        pthread_mutex_lock(&translate_lock);
        return;
    }
    atomic_fetch_add_explicit(&xlat_urgent, 1, memory_order_acq_rel);
    pthread_mutex_lock(&translate_lock);
    if (atomic_fetch_sub_explicit(&xlat_urgent, 1, memory_order_acq_rel) == 1) {
        pthread_mutex_lock(&xlat_urg_mu);
        pthread_cond_broadcast(&xlat_urg_cv);
        pthread_mutex_unlock(&xlat_urg_mu);
    }
}
static void xlat_unlock(void) {
    if (tl_inline_jobs) return;
    pthread_mutex_unlock(&translate_lock);
}
static Job *tjobs_head, *tjobs_tail;
static pthread_mutex_t tjobs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t tjobs_cond = PTHREAD_COND_INITIALIZER;
static void *translator(void *a) {
    (void)a;
    tl_translator = true;
    for (;;) {
        pthread_mutex_lock(&tjobs_lock);
        while (!tjobs_head) pthread_cond_wait(&tjobs_cond, &tjobs_lock);
        Job *j = tjobs_head;
        tjobs_head = j->next;
        if (!tjobs_head) tjobs_tail = NULL;
        pthread_mutex_unlock(&tjobs_lock);
        j->fn(j->arg);
        atomic_fetch_sub(&g_xlat_queued, 1);
        free(j);
        build_done_notify();
    }
    return NULL;
}
static bool sync_shaders(void);
static void run_translate(void (*fn)(void *), void *arg) {
    if (sync_shaders()) { fn(arg); return; }
    static bool started;
    if (!started) { started = true; pthread_t t; big_stack_thread(&t, translator); }
    Job *j = malloc(sizeof *j);
    if (!j) FATAL("[vk] cannot allocate shader worker job\n");
    j->fn = fn; j->arg = arg; j->next = NULL;
    atomic_fetch_add(&g_xlat_queued, 1);
    pthread_mutex_lock(&tjobs_lock);
    if (tjobs_tail) tjobs_tail->next = j; else tjobs_head = j;
    tjobs_tail = j;
    pthread_cond_signal(&tjobs_cond);
    pthread_mutex_unlock(&tjobs_lock);
}

static void run_job_ex(void (*fn)(void *), void *arg, bool urgent) {
    if (sync_shaders() || tl_inline_jobs) { fn(arg); return; }
    static bool started;
    if (!started) {
        started = true;
        // first entry into an area builds dozens of pipelines at once: use most of the CPU (draws wait for them)
        extern int plat_cpu_count(void);
        int cpus = plat_cpu_count();
        int n = xcde_shader_workers(cpus, SDL_GetSystemRAM(),
                  g_vk.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, g_settings.gpu_performance);
        static int logged;
        if (!logged++) LOG("[vk] %d shader workers (%d logical CPUs)\n", n, cpus);
        if (n > 16) n = 16;
        for (int i = 0; i < n; i++) { pthread_t t; big_stack_thread(&t, worker); }
    }
    Job *j = malloc(sizeof *j);
    if (!j) FATAL("[vk] cannot allocate shader worker job\n");
    j->fn = fn; j->arg = arg; j->next = NULL;
    atomic_fetch_add(&g_jobs_queued, 1);
    pthread_mutex_lock(&jobs_lock);
    if (urgent) {
        j->next = jobs_head;
        jobs_head = j;
        if (!jobs_tail) jobs_tail = j;
    } else {
        if (jobs_tail) jobs_tail->next = j; else jobs_head = j;
        jobs_tail = j;
    }
    pthread_cond_signal(&jobs_cond);
    pthread_mutex_unlock(&jobs_lock);
}
static void run_job(void (*fn)(void *), void *arg) { run_job_ex(fn, arg, false); }
static void run_job_urgent(void (*fn)(void *), void *arg) { run_job_ex(fn, arg, true); }

// [XCDE] T188: a job the workers take only when the normal queue is empty (nobody waits for it). Queued only from a
// worker's own job, so the workers exist.
static void run_job_low(void (*fn)(void *), void *arg) {
    Job *j = malloc(sizeof *j);
    if (!j) FATAL("[vk] cannot allocate shader worker job\n");
    j->fn = fn; j->arg = arg; j->next = NULL;
    pthread_mutex_lock(&jobs_lock);
    if (ljobs_tail) ljobs_tail->next = j; else ljobs_head = j;
    ljobs_tail = j;
    pthread_cond_signal(&jobs_cond);
    pthread_mutex_unlock(&jobs_lock);
}

// [XCDE] T174: a draw whose program or pipeline is still being built waits for it instead of being dropped. Dropped,
// an object's colour pass went missing while its depth prepass had drawn: the object flashed black for a frame (user
// report: grass on the title screen, characters and enemies the first time they show up; ~18,000 draws dropped in 6
// minutes of field play). The job is taken out of its queue and run here if no worker has started it yet, else this
// thread waits for that worker. The disk pipeline cache makes most builds a cache hit; the cost is a first-time hitch,
// which shader precompilation (T163) will remove. LARECOMP_ASYNC_SKIP=1: drop the draw as before.
static Job *take_job(Job **head, Job **tail, pthread_mutex_t *lk, void *arg) {
    pthread_mutex_lock(lk);
    Job *prev = NULL, *j = *head;
    while (j && j->arg != arg) prev = j, j = j->next;
    if (j) {
        if (prev) prev->next = j->next; else *head = j->next;
        if (*tail == j) *tail = prev;
    }
    pthread_mutex_unlock(lk);
    return j;
}
static uint64_t g_last_wait_ns;  // (the last wait_ready that waited: build-wait log)
static bool wait_ready(_Atomic int *state, void *arg) {
    static int skip = -1;
    if (skip < 0) skip = getenv("LARECOMP_ASYNC_SKIP") != NULL;
    g_last_wait_ns = 0;
    if (atomic_load(state) != 0 || skip) return atomic_load(state) == 1;
    uint64_t t0 = SDL_GetTicksNS();
    const char *was = g_rq_where;
    vk_rq_at("waiting for a shader / pipeline build");
    while (atomic_load(state) == 0) {
        Job *j = take_job(&tjobs_head, &tjobs_tail, &tjobs_lock, arg);
        bool xl = j != NULL;
        if (!j && (j = take_job(&jobs_head, &jobs_tail, &jobs_lock, arg))) atomic_fetch_sub(&g_jobs_queued, 1);
        if (j) { j->fn(j->arg); if (xl) atomic_fetch_sub(&g_xlat_queued, 1); free(j); build_done_notify(); continue; }
        if (pw_npending || pl_npending || lv_npending) prewarm_pump();  // (T163: a prewarmed pipeline waits there until its program is ready)
        if (atomic_load(state) != 0) break;
        pthread_mutex_lock(&build_done_mu);
        atomic_fetch_add_explicit(&g_build_waiters, 1, memory_order_seq_cst);
        if (atomic_load_explicit(state, memory_order_seq_cst) == 0)
            pthread_cond_wait(&build_done_cv, &build_done_mu);
        atomic_fetch_sub_explicit(&g_build_waiters, 1, memory_order_release);
        pthread_mutex_unlock(&build_done_mu);
    }
    if (tl_rq_worker) g_rq_where = was;
    stat_build_waits++;
    g_last_wait_ns = SDL_GetTicksNS() - t0;
    stat_build_wait_ns += g_last_wait_ns;
    hc_wait_ns += g_last_wait_ns; hc_wait_n++;
    return atomic_load(state) == 1;
}

// [PIPE-BUDGET] A draw waits for its pipeline build (above). On a GPU where the driver compiles whole pipelines slowly
// (AMD integrated: the pipeline libraries are off, see device.c) a big effect needs dozens of new pipelines at once and
// the render thread waited for all of them: 1 fps and the PC frozen. Per frame, after XCDE_PIPE_WAIT_MS of waiting
// (default 40 on AMD iGPU, 0 = no limit elsewhere) the draws whose pipeline isn't ready are skipped instead: the
// workers keep building them and they appear a few frames later. XCDE_PIPE_WAIT_MS=0 gives the old behaviour.
uint64_t renderer_present_count(void);
static uint64_t pb_frame, pb_used_ns;
// [FIX-TEX] Una textura nula, vacia o de un tipo que el shader no puede leer se sustituye por una textura "dummy". Antes solo se
// avisaba con XCDE_GLITCH_WATCH=1; ahora cada combinacion distinta (shader + ranura) queda en last_game.log una vez, para
// saber que shader dibuja con texturas sustitutas. Cuesta una busqueda en una tabla de 128 entradas, solo en ese caso raro.
static void dummy_report(const char *why, int stage, int slot, uint32_t tic, int shader_type, uint64_t fs, uint32_t target, uint32_t fmt, uint32_t w, uint32_t h) {
    static uint64_t seen[128];
    static int n;
    uint64_t key = (fs * 0x9E3779B97F4A7C15ull) ^ ((uint64_t)(stage + 1) << 56) ^ ((uint64_t)(slot + 1) << 48) ^ ((uint64_t)tic << 8) ^ (uint64_t)shader_type;
    if (!key) key = 1;
    for (int i = 0; i < n; i++) if (seen[i] == key) return;
    if (n >= 128) return;
    seen[n++] = key;
    LOG("[tex-fix] %s: stage %d unit %d pool slot %u, shader type %d, texture target %u fmt %#x %ux%u, fs %llx%c", why, stage, slot, tic, shader_type,
        target, fmt, w, h, (unsigned long long)fs, 10);
}
// [HUNT] "modo caceria" (XCDE_HUNT=1, o si existe skip_fs.txt junto al .exe): sirve para encontrar el fragment shader que pinta
// algo mal (p. ej. los toldos azules) y dejarlo saltado para siempre.
//   F6 / F7: shader anterior / siguiente (Shift: de 10 en 10) - se SALTA ese shader, mira si desaparece lo azul
//   F8: lo encontre -> guarda el hash en skip_fs.txt (se salta siempre, tambien sin XCDE_HUNT)
//   F5: dejar de saltar
// Los shaders son los distintos fragment shaders dibujados en el frame anterior, ordenados por hash.
volatile int g_hunt_step, g_hunt_save, g_hunt_reset;
static uint64_t g_skipfs[64];
static int g_nskipfs = -1;
static uint64_t hunt_cur[512], hunt_prev[512];
static int hunt_ncur, hunt_nprev, hunt_idx = -1;
static uint64_t hunt_frame = ~0ull, hunt_target, hunt_last;
static int hunt_on(void) {
    static int v = -1;
    if (v < 0) {
        v = getenv("XCDE_HUNT") != NULL;
        FILE *f = fopen("skip_fs.txt", "r");
        if (f) { v = 1; fclose(f); }
    }
    return v;
}
static void hunt_load_file(void) {
    FILE *f = fopen("skip_fs.txt", "r");
    if (!f) return;
    char ln[128];
    while (fgets(ln, sizeof ln, f) && g_nskipfs < 64) {
        uint64_t h = strtoull(ln, NULL, 16);
        if (h) { g_skipfs[g_nskipfs++] = h; LOG("[hunt] skip_fs.txt: fragment shader %016llx se salta siempre%c", (unsigned long long)h, 10); }
    }
    fclose(f);
}
static int hunt_cmp(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}
static bool hunt_draw(uint64_t h) {
    uint64_t f = renderer_present_count();
    if (f != hunt_frame) {  // new frame: last frame's distinct shaders become the list to step through
        hunt_frame = f;
        memcpy(hunt_prev, hunt_cur, (size_t)hunt_ncur * sizeof hunt_cur[0]);
        hunt_nprev = hunt_ncur; hunt_ncur = 0; hunt_last = 0;
        qsort(hunt_prev, (size_t)hunt_nprev, sizeof hunt_prev[0], hunt_cmp);
        if (g_hunt_reset) { g_hunt_reset = 0; hunt_idx = -1; hunt_target = 0; LOG("[hunt] saltos desactivados%c", 10); }
        if (g_hunt_step && hunt_nprev) {
            int st = g_hunt_step; g_hunt_step = 0;
            hunt_idx = hunt_idx < 0 ? (st > 0 ? st - 1 : hunt_nprev + st) : hunt_idx + st;
            if (hunt_idx < 0) hunt_idx = 0;
            if (hunt_idx >= hunt_nprev) hunt_idx = hunt_nprev - 1;
            hunt_target = hunt_prev[hunt_idx];
            LOG("[hunt] %d/%d: se salta el fragment shader %016llx%c", hunt_idx + 1, hunt_nprev, (unsigned long long)hunt_target, 10);
        }
        if (g_hunt_save) {
            g_hunt_save = 0;
            if (hunt_target && g_nskipfs < 64) {
                FILE *o = fopen("skip_fs.txt", "a");
                if (o) { fprintf(o, "%016llx\n", (unsigned long long)hunt_target); fclose(o); }
                g_skipfs[g_nskipfs++] = hunt_target;
                LOG("[hunt] GUARDADO en skip_fs.txt: fragment shader %016llx%c", (unsigned long long)hunt_target, 10);
                hunt_target = 0; hunt_idx = -1;
            }
        }
    }
    if (h && h != hunt_last) {
        hunt_last = h;
        int i = 0;
        while (i < hunt_ncur && hunt_cur[i] != h) i++;
        if (i == hunt_ncur && hunt_ncur < 512) hunt_cur[hunt_ncur++] = h;
    }
    return hunt_target && h == hunt_target;
}

static uint64_t pipe_wait_budget_ns(void) {
    static int64_t lim_ms = -1;
    if (lim_ms < 0) {
        const char *e = getenv("XCDE_PIPE_WAIT_MS");
        // [XCDE] Issue #261: default 2 ms per-frame wait budget for non-critical 3D draws so cold driver compiles
        // never hitch gameplay; fast GPL links (~0.01-0.3 ms) still finish on the same frame with zero pop-in.
        // Disabled (0) in deterministic/sync runs; XCDE_PIPE_WAIT_MS=0 restores strict synchronous waiting.
        lim_ms = e ? atoi(e) : (sync_shaders() || diag_deterministic() ? 0 : 2);
        if (lim_ms < 0) lim_ms = 0;
        if (lim_ms) LOG("[vk] pipeline wait budget: %lld ms per frame (XCDE_PIPE_WAIT_MS=0: off)%c", (long long)lim_ms, 10);
    }
    return (uint64_t)lim_ms * 1000000ull;
}
// [XCDE] Issue #261: budgeted wait for non-critical 3D draws. Fast cache/link hits finish immediately on the same
// frame; slow cold shader/pipeline compiles stay on the worker threads while the render thread yields at most the
// remaining frame budget and skips the draw for 1-3 frames instead of hitching.
static bool wait_ready_budget(_Atomic int *state, uint64_t budget_ns) {
    static int skip = -1;
    if (skip < 0) skip = getenv("LARECOMP_ASYNC_SKIP") != NULL;
    g_last_wait_ns = 0;
    int s = atomic_load(state);
    if (s != 0 || skip) return s == 1;
    uint64_t f = renderer_present_count();
    if (f != pb_frame) { pb_frame = f; pb_used_ns = 0; }
    if (pb_used_ns >= budget_ns) return false;
    uint64_t t0 = SDL_GetTicksNS();
    uint64_t rem = budget_ns - pb_used_ns;
    const char *was = g_rq_where;
    vk_rq_at("waiting for a shader / pipeline build (budgeted)");
    while ((s = atomic_load(state)) == 0) {
        if (pw_npending || pl_npending || lv_npending) prewarm_pump();
        uint64_t elapsed = SDL_GetTicksNS() - t0;
        if (elapsed >= rem) break;
        if ((s = atomic_load(state)) != 0) break;
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        uint64_t wait_ns = rem - elapsed;
        uint64_t nsec = (uint64_t)ts.tv_nsec + wait_ns;
        ts.tv_sec += (time_t)(nsec / 1000000000ull);
        ts.tv_nsec = (long)(nsec % 1000000000ull);
        pthread_mutex_lock(&build_done_mu);
        atomic_fetch_add_explicit(&g_build_waiters, 1, memory_order_seq_cst);
        if (atomic_load_explicit(state, memory_order_seq_cst) == 0)
            pthread_cond_timedwait(&build_done_cv, &build_done_mu, &ts);
        atomic_fetch_sub_explicit(&g_build_waiters, 1, memory_order_release);
        pthread_mutex_unlock(&build_done_mu);
    }
    if (tl_rq_worker) g_rq_where = was;
    uint64_t waited = SDL_GetTicksNS() - t0;
    g_last_wait_ns = waited;
    pb_used_ns += waited;
    stat_build_waits++;
    stat_build_wait_ns += waited;
    hc_wait_ns += waited; hc_wait_n++;
    return s == 1;
}

// ================================================================== state
typedef struct {
    NvnTexture *color[8];
    NvnTextureView cview[8];
    uint8_t has_cview[8];
    int ncolor;
    NvnTexture *depth;
    NvnTextureView dview;
    uint8_t has_dview;
} RtState;

typedef struct { uint64_t addr, size; } Range;
static void cull_note_write(Sub *submission, Range range);

static struct {
    RtState rt;
    bool rt_dirty;
    NvnProgram *program;
    uint8_t blend[8][8];
    uint32_t channel_mask;
    uint8_t color_state[4], ds[8], ms[0x18], poly[4];
    float poly_offset[3];
    float alpha_ref;  // [XCDE] T191 (color_state[2]: the alpha test compare)
    uint32_t attrib[32];
    int nattrib;
    uint32_t stream[16][2];
    int nstream;
    Range vbuf[16], ubuf[6][18], sbuf[6][16];
    uint64_t tex[6][32], img[6][8];
    uint32_t tex_bound_mask[6];
    uint32_t tex_uint_mask[6];
    uint8_t tex_uint_dirty[6];
    uint32_t skey_gen, pipe_gen, dyn_gen, eds3_gen;
    NvnDescPool *tpool, *spool;
    float viewport[16][4];
    int32_t scissor[16][4];
    float depth_range[16][2];
    float blend_color[4];
    uint32_t stencil_ref[2], stencil_mask[2], stencil_vmask[2];
    bool prim_restart;
    uint32_t restart_index;

    Range xfb_buf[4];      // [XCDE] T134: transform feedback buffers, capture active, bytes captured into buffer 0
    bool xfb_on, raster_discard;
    uint64_t xfb_written;
} st;
static RtState open_rt;  // [XCDE] active Vulkan render pass attachments (for subset RT continuation)
static uint32_t g_xfbp[8];  // [XCDE] T134: the current draw's XfbP uniform (shader.h XFB_PARAM_INDEX; set in draw_)

uint32_t nvn_window_origin(void);
uint32_t nvn_depth_mode(void);
bool renderer_origin_lower_left(void) { return nvn_window_origin() == 0; }

// (LARECOMP_VK_PROF) called once per presented frame: frames over 50 ms are logged with where their time went.
// present_ns: time in backend_present's acquire/blit/present.
void vk_prof_frame(uint64_t frame, uint64_t present_ns) {
    if (!prof) return;
    static uint64_t last_t, l_exec, l_wait, l_draws, l_subs;
    uint64_t now = SDL_GetTicksNS();
    if (last_t && now - last_t > 50000000) {
        uint64_t dt = now - last_t, ex = cum_exec - l_exec, wt = cum_wait - l_wait;
        LOG("[hitch] frame %llu: %.0f ms = backend exec %.1f (of which GPU waits %.1f) + present %.1f + other %.1f; %llu draws, "
            "%llu submits, compiles %d pending\n", (unsigned long long)frame, dt / 1e6, ex / 1e6, wt / 1e6, present_ns / 1e6,
            ((double)dt - ex - present_ns) / 1e6, (unsigned long long)(cum_draws - l_draws), (unsigned long long)(cum_submits - l_subs),
            atomic_load(&stat_compiles));
    }
    last_t = now; l_exec = cum_exec; l_wait = cum_wait; l_draws = cum_draws; l_subs = cum_submits;
}

const char *renderer_stats(void) {
    xcde_foliage_cpu_report(renderer_present_count());
    if (cliff_batch_groups) {  // [XCDE] T-CLIFF-BATCH
        LOG("[cliff-batch] %llu logical draws in %llu instanced draws\n",
            (unsigned long long)(cliff_batch_groups + cliff_batch_saved), (unsigned long long)cliff_batch_groups);
        cliff_batch_groups = cliff_batch_saved = 0;
    }
    if (mdi_batch_groups) {
        LOG("[mdi-batch] %llu logical draws in %llu indirect draws\n",
            (unsigned long long)(mdi_batch_groups + mdi_batch_saved), (unsigned long long)mdi_batch_groups);
        mdi_batch_groups = mdi_batch_saved = 0;
    }
    if (material_buckets || equivalent_programs || shared_depth_buckets) {
        LOG("[mdi-batch] %llu bindless material buckets (%llu GPU-culled), %llu equivalent program binds merged, %llu shared depth buckets\n",
            (unsigned long long)material_buckets, (unsigned long long)material_gpu_buckets, (unsigned long long)equivalent_programs,
            (unsigned long long)shared_depth_buckets);
        material_buckets = material_gpu_buckets = equivalent_programs = shared_depth_buckets = 0;
    }
    if (depth_prepass_groups || guest_depth_draws) {
        LOG("[depth-prepass] %llu new opaque buckets, %llu guest depth draws with no fragment shader\n",
            (unsigned long long)depth_prepass_groups, (unsigned long long)guest_depth_draws);
        depth_prepass_groups = guest_depth_draws = 0;
    }
    if (gpu_draw_groups) {
        LOG("[gpu-draw] %llu GPU-generated indirect buckets, %llu sorted depth buckets\n",
            (unsigned long long)gpu_draw_groups, (unsigned long long)sorted_depth_groups);
        gpu_draw_groups = sorted_depth_groups = 0;
    }
    if (gpu_draw_heap_dependencies) {
        LOG("[gpu-draw] %llu buckets kept in guest order after a heap writer\n",
            (unsigned long long)gpu_draw_heap_dependencies);
        gpu_draw_heap_dependencies = 0;
    }
    if (gpu_draw_mesh_bounds) {
        LOG("[gpu-draw] %llu mesh bounds builds, %llu shared bounds references\n",
            (unsigned long long)gpu_draw_mesh_bounds, (unsigned long long)gpu_draw_bounds_hits);
        gpu_draw_mesh_bounds = gpu_draw_bounds_hits = 0;
    }
    if (gpu_geometry_buckets) {
        LOG("[gpu-draw] %llu device-local geometry buckets, %.2f MiB copied, %llu range reuses, %.2f MiB retained\n",
            (unsigned long long)gpu_geometry_buckets, gpu_geometry_bytes / 1048576.0,
            (unsigned long long)gpu_geometry_reuses, gpu_geometry_resident_bytes / 1048576.0);
        gpu_geometry_buckets = gpu_geometry_bytes = gpu_geometry_reuses = gpu_geometry_resident_bytes = 0;
    }
    bc_flush_stats();
    static int dumps;
    if (dumps++ < 3) {
        LOG("[vk] command counts:");
        for (int i = 0; i < CMD_COUNT; i++) if (op_counts[i]) LOG(" %d:%llu", i, (unsigned long long)op_counts[i]);
        LOG("\n");
    }
    extern uint64_t g_tex_bytes, g_tex_astc_bytes;  // (textures.c)
    snprintf(stats_text, sizeof stats_text,
             "%llu draws, %llu skipped, %llu passes (kept %llu, clr %llu), %llu dispatches, %llu flushes (starved %llu), wait %.0fms, compile %d, fbcopy %llu, upload %.1fMB, occlusion %llu (%llu hidden), build waits %llu (%.1fms), prewarm %llu progs %llu pipes, gpl cached %llu linked %llu libs %llu optimized %llu, textures %.0f MB (astc %.0f MB), pipelines %u",
             (unsigned long long)stat_draws, (unsigned long long)stat_skipped, (unsigned long long)stat_passes,
             (unsigned long long)stat_subset_kept, (unsigned long long)stat_clear_saved,
             (unsigned long long)stat_dispatches, (unsigned long long)stat_flushes, (unsigned long long)stat_starve_submits, (double)stat_wait_ns / 1e6,
             atomic_exchange(&stat_compiles, 0), (unsigned long long)stat_feedback_copies, (double)stat_upload_bytes / 1048576.0,
             (unsigned long long)stat_occ_reports, (unsigned long long)stat_occ_hidden, (unsigned long long)stat_build_waits,
             stat_build_wait_ns / 1e6, (unsigned long long)stat_prewarm_progs, (unsigned long long)stat_prewarm_pipes,
             (unsigned long long)atomic_exchange(&stat_gpl_cached, 0), (unsigned long long)atomic_exchange(&stat_gpl_linked, 0),
             (unsigned long long)atomic_exchange(&stat_gpl_libs, 0), (unsigned long long)atomic_exchange(&stat_gpl_opt, 0),
             g_tex_bytes / 1048576.0, g_tex_astc_bytes / 1048576.0, pipe_count());
    stat_subset_kept = stat_clear_saved = 0;
    stat_feedback_copies = stat_upload_bytes = stat_occ_reports = stat_occ_hidden = stat_build_waits = stat_build_wait_ns = 0;
    fb_stats_flush();
    if (instance_heap_binds || instance_cached_binds || instance_ring_binds) {
        LOG("[instance-bind] guest heap %llu, cache or mirror %llu, transient ring %llu\n",
            (unsigned long long)instance_heap_binds, (unsigned long long)instance_cached_binds,
            (unsigned long long)instance_ring_binds);
        instance_heap_binds = instance_cached_binds = instance_ring_binds = 0;
    }
    {
        extern void vk_alias_stats(void);
        vk_alias_stats();
    }
    if (prof) {
        prof_up = prof_up_ns;
        prof_up_ns = 0;
        {   // [XCDE] T169: memory report every ~10 s ("[mem]"): process, guest window, GPU heaps, our own caches
            static int nm;
            if (nm++ % 5 == 0) {
                extern void plat_mem_info(uint64_t *priv, uint64_t *ws, uint64_t *guest_commit);
                extern uint64_t kernel_heap_size(void);
                uint64_t pv, ws, gc;
                plat_mem_info(&pv, &ws, &gc);
                VmaBudget bud[VK_MAX_MEMORY_HEAPS];
                vmaGetHeapBudgets(g_vk.vma, bud);
                const VkPhysicalDeviceMemoryProperties *mp;
                vmaGetMemoryProperties(g_vk.vma, &mp);
                char heaps[512] = "";
                for (uint32_t h = 0; h < mp->memoryHeapCount && h < 4; h++) {
                    size_t l = strlen(heaps);
                    snprintf(heaps + l, sizeof heaps - l, " heap%u(%s) ours %.0f MB of %.0f, process %.0f MB, budget %.0f MB", h,
                             mp->memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ? "device" : "host",
                             bud[h].statistics.allocationBytes / 1048576.0, bud[h].statistics.blockBytes / 1048576.0, bud[h].usage / 1048576.0,
                             bud[h].budget / 1048576.0);
                }
                { static int mm = -1; if (mm < 0) mm = getenv("XCDE_MEM_MAP") != NULL; if (mm && nm % 30 == 1) { extern void plat_mem_map(void); plat_mem_map(); } }
                LOG("[mem] private %.0f MB, working set %.0f MB, guest committed %.0f MB (heap %.0f MB); vertex cache %.0f MB, ring %d x 64 MB;%s\n",
                    pv / 1048576.0, ws / 1048576.0, gc / 1048576.0, kernel_heap_size() / 1048576.0, vc_bytes_mb(), ring_chunks(), heaps);
            }
        }
        size_t n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | gpu %.0f cpu exec %.0f draw %.0f (pre %.0f key %.0f dyn %.0f sets %.0f tex %.0f (upload %.0f) vtx %.0f) submit %.0f ms",
                 prof_gpu / 1e6, prof_exec / 1e6, prof_draw / 1e6, prof_pre / 1e6, prof_key / 1e6, prof_dyn / 1e6, prof_sets / 1e6,
                 prof_tex / 1e6, prof_up / 1e6, prof_vtx / 1e6, prof_submit / 1e6);
        extern uint64_t prof_tex_checks, prof_tex_samples, prof_tex_full, prof_tex_full_bytes, prof_tex_dyn;
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | tex checks %llu samples %llu full %llu (%.1f MB, dynamic %llu)",
                 (unsigned long long)prof_tex_checks, (unsigned long long)prof_tex_samples, (unsigned long long)prof_tex_full,
                 prof_tex_full_bytes / 1048576.0, (unsigned long long)prof_tex_dyn);
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | pass ends:");
        for (int l = 0; l < 16384; l++)
            if (prof_end_line[l] > 20) { n = strlen(stats_text); snprintf(stats_text + n, sizeof stats_text - n, " %d:%u", l, prof_end_line[l]); }
        memset(prof_end_line, 0, sizeof prof_end_line);
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | views created %llu | counters gpu %llu | pace %s, %llu frames over", (unsigned long long)prof_views_created,
                 (unsigned long long)stat_counters_gpu, pace_slow ? "30" : "60", (unsigned long long)stat_pace_over);
        stat_counters_gpu = stat_pace_over = 0;
        {
            extern uint64_t prof_vc_hits, prof_vc_bypass, prof_vc_copied, prof_vc_queries, prof_vc_scan_pages, prof_vc_scan_ns;
            extern uint64_t prof_vc_new_bytes, prof_vc_dirty_bytes, prof_vc_evicts, prof_vc_fb256;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n,  " | vcache %llu hit %llu in place %.1f MB copied (new %.1f dirty %.1f evict %llu fb256 %llu), %llu queries %.2f ms, %llu pages written",
                     (unsigned long long)prof_vc_hits, (unsigned long long)prof_vc_bypass, prof_vc_copied / 1048576.0,
                     prof_vc_new_bytes / 1048576.0, prof_vc_dirty_bytes / 1048576.0, (unsigned long long)prof_vc_evicts,
                     (unsigned long long)prof_vc_fb256,
                     (unsigned long long)prof_vc_queries, prof_vc_scan_ns / 1e6, (unsigned long long)prof_vc_scan_pages);
            prof_vc_hits = prof_vc_bypass = prof_vc_copied = prof_vc_queries = prof_vc_scan_pages = prof_vc_scan_ns = 0;
            prof_vc_new_bytes = prof_vc_dirty_bytes = prof_vc_evicts = prof_vc_fb256 = 0;
            extern uint64_t prof_tex_watch_skips, stat_bar_full, stat_bar_att, stat_bar_none, stat_bar_why[6], stat_bar_mem, stat_bar_gfx;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " | tex unwritten %llu | same prog %llu pipe %llu | pass barriers full %llu (ended %llu dirty %llu hazard %llu alias %llu forced %llu war %llu) graphics %llu memory %llu attachment %llu none %llu", (unsigned long long)prof_tex_watch_skips,
                     (unsigned long long)prof_same_prog, (unsigned long long)prof_same_pipe, (unsigned long long)stat_bar_full,
                     (unsigned long long)stat_bar_why[0], (unsigned long long)stat_bar_why[1], (unsigned long long)stat_bar_why[2],
                     (unsigned long long)stat_bar_why[3], (unsigned long long)stat_bar_why[4], (unsigned long long)stat_bar_why[5],
                     (unsigned long long)stat_bar_gfx, (unsigned long long)stat_bar_mem, (unsigned long long)stat_bar_att, (unsigned long long)stat_bar_none);
            memset(stat_bar_why, 0, sizeof stat_bar_why);
            prof_same_prog = prof_same_pipe = 0; stat_bar_full = stat_bar_att = stat_bar_none = stat_bar_mem = stat_bar_gfx = 0;
            prof_tex_watch_skips = 0;
            if (bar_hist_n) {
                n = strlen(stats_text);
                snprintf(stats_text + n, sizeof stats_text - n, " | barbits");
                for (int i = 0; i < bar_hist_n; i++) {
                    n = strlen(stats_text);
                    snprintf(stats_text + n, sizeof stats_text - n, " %#x:%llu/%llu(nomw:%llu)", bar_hist[i].bits,
                             (unsigned long long)bar_hist[i].in_pass, (unsigned long long)bar_hist[i].total,
                             (unsigned long long)bar_hist[i].no_memwr);
                }
                bar_hist_n = 0;
            }
        }
        pthread_mutex_lock(&wait_tab_lock);
        for (int i = 0; i < 12 && wait_tab[i].why; i++) {
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, "%s%s %llux %.0f ms", i ? "," : " | waits:", wait_tab[i].why,
                     (unsigned long long)wait_tab[i].n, wait_tab[i].ns / 1e6);
        }
        memset(wait_tab, 0, sizeof wait_tab);
        pthread_mutex_unlock(&wait_tab_lock);
        prof_views_created = 0;
        prof_tex_checks = prof_tex_samples = prof_tex_full = prof_tex_full_bytes = prof_tex_dyn = 0;
        prof_exec = prof_draw = prof_sets = prof_vtx = prof_submit = prof_pre = prof_key = prof_dyn = prof_tex = prof_up = prof_gpu = 0;
    }
    stat_draws = stat_skipped = stat_passes = stat_dispatches = stat_flushes = stat_wait_ns = stat_starve_submits = 0;
    return stats_text;
}

static uint32_t g_skey_gen = 1, g_pipe_gen = 1, g_eds3_gen = 1;
static void st_defaults(void) {
    memset(&st, 0, sizeof st);
    memset(st.tex_uint_dirty, 1, sizeof st.tex_uint_dirty);
    st.skey_gen = ++g_skey_gen;
    st.pipe_gen = ++g_pipe_gen;
    st.eds3_gen = ++g_eds3_gen;
    for (int i = 0; i < 16; i++) {
        st.viewport[i][2] = 1280; st.viewport[i][3] = 720;
        st.scissor[i][2] = 16384; st.scissor[i][3] = 16384;
        st.depth_range[i][1] = 1.0f;
    }
    st.channel_mask = 0xFFFFFFFF;
    st.stencil_mask[0] = st.stencil_mask[1] = 0xFF;
    st.stencil_vmask[0] = st.stencil_vmask[1] = 0xFF;
    st.ds[1] = 1; st.ds[2] = 2;
    st.poly[1] = 1; st.poly[2] = 2;
    for (int i = 0; i < 8; i++) { st.blend[i][1] = 2; st.blend[i][2] = 1; st.blend[i][3] = 2; st.blend[i][4] = 1; st.blend[i][5] = 1; st.blend[i][6] = 1; }
}

static void nvn_fmt_flags_init(void);
void vk_exec_init(void) {
    nvn_fmt_flags_init();
    prof = getenv("LARECOMP_VK_PROF") != NULL;
    metrics_on = getenv("XCDE_METRICS") != NULL;
    const char *regions = getenv("XCDE_FB_REGIONS");
    fb_regions = regions && atoi(regions) != 0;
    const char *prepass = getenv("XCDE_DEPTH_PREPASS");
    depth_prepass = prepass && atoi(prepass) != 0 && g_vk.eds3 && g_vk.feedback_local_read;
    gpu_draw_shared_depth = !prepass || atoi(prepass) != 0;
    const char *cull = getenv("XCDE_GPU_DRAW_CULL");
    const char *geometry = getenv("XCDE_GPU_DRAW_GEOMETRY");
    bool geometry_requested = !geometry || strcmp(geometry, "1") == 0;
    bool radv_navi21 = g_vk.driver_props.driverID == VK_DRIVER_ID_MESA_RADV && g_vk.props.deviceID == 0x73bf;
    gpu_draw_cull = g_vk.multi_draw_indirect && g_vk.eds3 &&
        (cull ? strcmp(cull, "1") == 0 : radv_navi21 || geometry_requested);
    gpu_draw_geometry = gpu_draw_cull && geometry_requested;
    const char *materials = getenv("XCDE_GPU_DRAW_MATERIALS");
    if (!materials || strcmp(materials, "1") == 0) {
        gpu_draw_materials = g_vk.draw_material_indexing && g_vk.multi_draw_indirect;
        LOG("[mdi-batch] bindless materials %s\n", gpu_draw_materials ? "enabled" : "unsupported by this device");
    }
    instance_audit = getenv("XCDE_INSTANCE_AUDIT") != NULL;
    opaque_batch_max_triangles = 0;
    const char *batch_limit = getenv("XCDE_OPAQUE_BATCH_MAX_TRIANGLES");
    if (batch_limit && batch_limit[0] >= '0' && batch_limit[0] <= '9') {
        char *end;
        unsigned long long limit = strtoull(batch_limit, &end, 10);
        if (!*end && limit <= UINT32_MAX) opaque_batch_max_triangles = (uint32_t)limit;
    }
    if (opaque_batch_max_triangles)
        LOG("[vk] opaque indexed batching limited to %u triangles per mesh\n", opaque_batch_max_triangles);
    uint32_t nq=0;
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys,&nq,NULL);
    VkQueueFamilyProperties *queues=calloc(nq,sizeof *queues);
    if (queues) {
        vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys,&nq,queues);
        if (g_vk.qfam<nq) gpu_timestamp_bits=queues[g_vk.qfam].timestampValidBits;
        free(queues);
    }
    if (gpu_timestamp_bits && !(getenv("XCDE_GPU_TIMING") && !atoi(getenv("XCDE_GPU_TIMING")))) {
        prof_up_ns = 0;
        VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = SUBS * 4};
        if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &prof_qp) != VK_SUCCESS) prof_qp = VK_NULL_HANDLE;
    }
    st_defaults();
    // [XCDE] Pre-allocate 2 transient chunks at init so mid-gameplay upload spikes never stall on a 64 MB vmaCreateBuffer.
    if (g_vk.vma && !nchunks) {
        new_chunk(CHUNK_SIZE);
        new_chunk(CHUNK_SIZE);
    }
}

void renderer_texture_scale(NvnTexture *t, float *sx, float *sy);
bool renderer_texture_presented(NvnTexture *t);
bool renderer_texture_first_write(NvnTexture *t);
bool renderer_texture_level_fresh(NvnTexture *t);
bool renderer_texture_frame_fresh(NvnTexture *t);
void renderer_texture_mark_presented(NvnTexture *t);
uint64_t renderer_present_count(void);
void renderer_save_texture_tex(TexBackend *b, const char *path);
static float pass_sx = 1, pass_sy = 1;
static float vp_sx = 1, vp_sy = 1, vp_ox = 0, vp_oy = 0;
static uint8_t vp_wide;  // [XCDE] GitHub #97: the current draw's ShaderKey.wide_ui (its viewport grows by that q)
static float tex_sc[2][64][2];
static uint8_t tex_d16[2][64];  // [XCDE] T243: the texture bound to the unit is D16 (rscale[1 + unit].z: the shader rounds a
static bool ti_d16;             // compare reference to 16 bits, as Maxwell does); ti_d16: texture_info's last answer
static uint8_t tex_depth[2][64];  // [XCDE] #96: the texture bound to the unit is a depth format (rscale[1 + unit].w:
static bool ti_depth;             // rgather reads its own physical 2x2, not guest texel centres); texture_info's answer
// [XCDE] #96 half-res grid: this draw's fragment shader gathers a scaled half-res texture (guest w x h, scale sx, sy).
// The game's nearest-depth upsample works in that texture's guest texels: the vertex shader passes uv * (w, h), the
// fragment shader floors it, gathers the cell's four depths and samples the half-res buffers at (cell + offset) /
// (w, h). Scaled, every choice covers a whole guest cell (6x6 px at 4K): blocky, flickering outlines wherever an
// object meets shadow (lighting passes, the half-res composite). For such a draw, constant rows (w, h, 1/w, 1/h) in
// the vertex / fragment buffers are given the texture's physical size and its gather reads physical texels, so the
// pass runs as if the game's half resolution were the scaled one. Only when the VERTEX constants hold that row (the
// uv * (w, h) varying): the depth downsample also gathers a scaled half-res texture and has no grid to move.
// XCDE_HALFRES_GRID=0: off.
static struct { bool on, vs_hit; uint32_t w, h; float sx, sy; } g_hr;
static VkSpan hr_patch(int stage, const void *src, uint64_t have, uint64_t size);
static uint32_t tex_wh[2][64][2];
static bool tex_presented[2][64];      // [XCDE] frost fix: the unit's texture is the presented (widened) window texture
static uint32_t tex_alloc[2][64][2];   // and its (backend) allocation size, for the centred 16:9 box map
static bool ti_presented;              // texture_info's last answer
static uint32_t ti_alloc[2];
static int g_draw_wide_remap;          // the wide-box classification's verdict for the current draw: 1 = non-composite

// [XCDE] GitHub #120: rgather's guest-texel gather on a non-depth texture at a fractional scale reads each guest
// centre by interpolation (rscale[1 + unit].w = 2, scaled_gather.h), not from the nearest physical texel. At 1.5x
// the nearest texel's offset from the centre alternates from cell to cell; since #96 the half-res depth holds a value
// per physical pixel, and the shadow mask's dithered depth compare turned that alternation into a grid over sunlit
// surfaces. Integer scales land on texel centres and keep the nearest read. XCDE_RGATHER_LERP=0: nearest everywhere.
static bool rgather_lerp(const float sc[2]) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("XCDE_RGATHER_LERP"); on = !(e && *e == '0'); }
    return on && (sc[0] != floorf(sc[0]) || sc[1] != floorf(sc[1]));
}

// ================================================================== render passes
static VkFormat pass_color[8], pass_depth, pass_stencil;
static uint32_t pass_ncolor, pass_samples = 1, pass_w, pass_h;
static int debug_pass_no;
static void vk_debug_save_pass(TexBackend *tb) {
    char path[256];
    static uint64_t debug_pass_frame = ~0ull;
    static int multi = -1;
    if (multi < 0) multi = getenv("LARECOMP_DEBUG_FRAMES") != NULL;

    extern bool g_hud_debug_dump;
    bool numbered = multi || g_hud_debug_dump;
    if (numbered && renderer_present_count() != debug_pass_frame) {
        debug_pass_frame = renderer_present_count();
        debug_pass_no = 0;
    }

    if (numbered)
        snprintf(path, sizeof path, "build/pass_%llu_%03d.png",
                 (unsigned long long)debug_pass_frame, debug_pass_no++);
    else
        snprintf(path, sizeof path, "build/pass_%03d.png", debug_pass_no++);

    renderer_save_texture_tex(tb, path);
}

// Redundant-state filter: what draw() last set in the current command buffer, so unchanged pipeline binds, dynamic
// state and vertex / index buffer binds are not recorded again (a draw used to issue ~20 vkCmd* calls; most repeat the
// previous draw's). Forgotten (ss_forget) whenever something else may have recorded state: a new command buffer, a new
// render pass (present, ImGui, post-processing and copies all run between game passes) and the clear pipeline.
// Descriptor sets are not filtered: every draw writes new ones (sharing identical sets within a submission was tried:
// a third matched, but comparing them cost more than allocating and writing them on NVIDIA).
// LARECOMP_VK_STATE_FILTER=0: every draw sets everything, as before.
enum { SS_PIPE = 1 << 0, SS_DT = 1 << 1, SS_DW = 1 << 2, SS_DOP = 1 << 3, SS_STEN = 1 << 4, SS_SFACE0 = 1 << 5, SS_SFACE1 = 1 << 6,
       SS_BC = 1 << 7, SS_CULL = 1 << 8, SS_FF = 1 << 9, SS_TOPO = 1 << 10, SS_PRE = 1 << 11, SS_DBE = 1 << 12, SS_DB = 1 << 13,
       SS_VP = 1 << 14, SS_SC = 1 << 15, SS_IB = 1 << 16, SS_POLY = 1 << 17, SS_WMASK = 1 << 18, SS_BLENDE = 1 << 19, SS_BLENDEQ = 1 << 20 };
static struct {
    uint32_t known;  // SS_* bits: the value below is what the command buffer has
    uint32_t vb_known;  // per vertex binding
    VkPipeline pipe;
    VkBool32 dt, dw, sten, pre, dbe;
    VkCompareOp dop;
    uint32_t sface[2][7];  // fail, pass, depth fail, compare, compare mask, write mask, reference
    float bc[4], db[3];
    VkCullModeFlags cull;
    VkFrontFace ff;
    VkPrimitiveTopology topo;
    VkPolygonMode poly_mode;
    uint32_t wmask_n, blende_n, blendeq_n;
    VkColorComponentFlags wmask[8];
    VkBool32 blende[8];
    VkColorBlendEquationEXT blendeq[8];
    VkViewport vp;
    VkRect2D sc;
    VkBuffer ib; VkDeviceSize io; VkIndexType it;
    VkBuffer vb[17]; VkDeviceSize vo[17], vsz[17];
    VkPipelineLayout descriptor_layout;
    VkDescriptorSet descriptor_sets[3];
    unsigned descriptor_known;
    VkPipelineLayout push_layout;
    uint32_t push_set, push_n;
    uint64_t push_h1, push_h2;
    uint8_t push_known;
    uint32_t dyn_gen, dyn_key;
    uint8_t dyn_valid;
    uint32_t eds3_gen, eds3_out_mask, eds3_nc;
    uint8_t eds3_valid;
    bool eds3_hdr_hud;
} ss;
static uint32_t g_dyn_gen = 1;
static uint64_t g_fast_gen = 1;  // [XCDE] Perf: monotonic counter for repeat-draw fast path
static uint64_t g_stage_desc_gen[2] = {1, 1};  // [XCDE] Perf: per-stage (VS/FS) descriptor generation
static uint64_t g_stage_tex_gen[2] = {1, 1};   // [XCDE] Perf: per-stage (VS/FS) texture/image binding generation
static uint64_t g_stage_sbuf_gen[2] = {1, 1};  // [XCDE] Perf: per-stage (VS/FS) storage buffer binding generation
static int ss_on = -1;
static void ss_forget(void) { ss.known = 0; ss.vb_known = 0; ss.descriptor_known = 0; ss.push_known = 0; ss.dyn_valid = 0; ss.eds3_valid = 0; g_fast_gen++; g_stage_desc_gen[0]++; g_stage_desc_gen[1]++; g_stage_tex_gen[0]++; g_stage_tex_gen[1]++; g_stage_sbuf_gen[0]++; g_stage_sbuf_gen[1]++; }
void vk_bind_graphics_sets(VkCommandBuffer cb, VkPipelineBindPoint point, VkPipelineLayout layout,
                                 uint32_t first, uint32_t count, const VkDescriptorSet *sets,
                                 uint32_t dynamic_count, const uint32_t *offsets) {
    bool same=ss.descriptor_layout==layout && first+count<=3 && !dynamic_count;
    for (unsigned i=0;same && i<count;i++)
        same=(ss.descriptor_known&(1u<<(first+i))) && ss.descriptor_sets[first+i]==sets[i];
    if (same) return;
    vkCmdBindDescriptorSets(cb,point,layout,first,count,sets,dynamic_count,offsets);
    if (ss.descriptor_layout!=layout || dynamic_count) { ss.descriptor_known=0; ss.push_known=0; }
    ss.descriptor_layout=layout;
    if (!dynamic_count) for (unsigned i=0;i<count && first+i<3;i++) {
        ss.descriptor_sets[first+i]=sets[i]; ss.descriptor_known|=1u<<(first+i);
    }
}
static bool ss_enabled(void) {
    if (ss_on < 0) { const char *e = getenv("LARECOMP_VK_STATE_FILTER"); ss_on = !e || atoi(e) != 0; }
    return ss_on;
}
// true: the state must be recorded (and is remembered as known)
static inline bool ss_need(uint32_t bit, bool same) {
    if (ss_on && (ss.known & bit) && same) return false;
    ss.known |= bit;
    return true;
}

// [XCDE] T152: XCDE_CHECK_NAN=<N> - every N-th presented frame, each floating-point colour attachment is read back when
// its pass ends and scanned for NaN / Inf ("[check-nan]" lines: frame, pass, target, counts, first texel). NaN in
// lighting / post buffers turns into black or white blotches downstream.
static TexBackend *pass_tb[8];
static VkFormat pass_tb_fmt[8];
static int pass_no_in_frame;
static uint64_t pass_frame_seen = ~0ull;

// [XCDE] HDR source verification: when enabled, keep the scene input bound to the XC1 LUT pass and
// read it together with that pass's output, before later UI draws modify the output image.
static bool hdr_raw_pending;
static TexBackend *hdr_raw_input, *hdr_raw_output;
static uint64_t hdr_raw_frame;
static int hdr_raw_enabled = -1;
extern volatile int g_hdr_raw_frame_request;
static _Atomic bool hdr_lut_override_loaded;
static bool hdr_ui_scene_pending;
static TexBackend *hdr_ui_scene_target;
static uint64_t hdr_ui_scene_frame;
extern void vk_hdr_note_scene(TexBackend *target, bool pq);
extern bool vk_hdr_float_hud_supported(void);
static TexBackend *pass_hdr_hud, *draw_hdr_hud;
static TexBackend *pass_hdr_precise;
static uint64_t hdr_portrait_grade_frame = UINT64_MAX;
static uint64_t hdr_equipment_room_frame = UINT64_MAX;
static bool draw_hdr_portrait;
// Bits identify linear blur, PQ live input, and blur derived from the live snapshot.
static unsigned draw_hdr_menu_blur;
static bool draw_hdr_save_thumbnail;
static bool draw_hdr_vision_white;
static TexBackend *draw_hdr_menu_scene;
static int draw_hdr_menu_scene_slot;

static bool hdr_portrait_target(void) {
    return st.rt.ncolor == 1 && st.rt.color[0] &&
           st.rt.color[0]->width == 192 && st.rt.color[0]->height == 544 &&
           st.rt.color[0]->format == 0x25;
}
static bool draw_hdr_precise;
extern bool vk_hdr_precision_supported(void);
extern TexBackend *vk_hdr_precision_begin(VkCommandBuffer cb, TexBackend *guest, bool preserve);
extern void vk_hdr_precision_end(VkCommandBuffer cb, TexBackend *precise, TexBackend *guest);
static uint64_t loading_backdrop_frame = UINT64_MAX;
static VkImage loading_backdrop_image;
extern TexBackend *vk_hdr_hud_layer(TexBackend *scene);
extern TexBackend *vk_hdr_chance_begin(VkCommandBuffer cb, TexBackend *scene);
extern bool vk_hdr_layer_ready(TexBackend *scene);
extern bool vk_hdr_scene_is_pq(const TexBackend *scene);
extern TexBackend *vk_hdr_menu_scene(const TexBackend *source, bool allow_previous);
extern bool vk_hdr_frontend_backdrop(const TexBackend *scene);
extern bool vk_hdr_menu_has_solid_backdrop(const TexBackend *scene);
extern void vk_hdr_note_menu_weight(TexBackend *scene, TexBackend *mask, float weight, bool backdrop);
extern void vk_hdr_split_menu_hud(VkCommandBuffer cb, TexBackend *scene, bool system_menu);
extern void vk_hdr_resolve_system_field(VkCommandBuffer cb, TexBackend *scene,
                                        TexBackend *mask, float blur_opacity);
extern bool xcde_system_menu_active(void);
extern void vk_hdr_note_field_draw(TexBackend *scene);
extern bool vk_hdr_field_split(const TexBackend *scene);
extern void vk_hdr_note_frontend_backdrop(TexBackend *scene, bool portraits);

static bool hdr_equipment_grade(void) {
    return hdr_equipment_room_frame == renderer_present_count() &&
           st.rt.ncolor == 1 && st.rt.color[0] && st.rt.color[0]->width == 1280 &&
           st.rt.color[0]->height == 720 && st.rt.color[0]->format == 0x25 &&
           st.program->stages[1].code_hash == 0xdd4383c61188347eull;
}
extern bool vk_hdr_tip_layer(TexBackend *scene);
extern void vk_hdr_layer_begin(VkCommandBuffer cb, TexBackend *src, bool tip);
extern void vk_hdr_ui_capture_scene(VkCommandBuffer cb, TexBackend *src);
static void hdr_raw_dump(TexBackend *src, TexBackend *dst, uint64_t frame) {
    if (!src || !dst || !src->image || !dst->image || src->samples != 1 || dst->samples != 1 ||
        src->layers != 1 || dst->layers != 1 || src->width != dst->width || src->height != dst->height ||
        (src->format != VK_FORMAT_B10G11R11_UFLOAT_PACK32 && src->format != VK_FORMAT_R16G16B16A16_SFLOAT) ||
        (dst->format != VK_FORMAT_R8G8B8A8_UNORM && dst->format != VK_FORMAT_R16G16B16A16_SFLOAT)) {
        LOG("[hdr-raw] frame %llu skipped: incompatible images (src %p %ux%u fmt %d, dst %p %ux%u fmt %d)\n",
            (unsigned long long)frame, (void *)src, src ? src->width : 0, src ? src->height : 0, src ? src->format : 0,
            (void *)dst, dst ? dst->width : 0, dst ? dst->height : 0, dst ? dst->format : 0);
        return;
    }
    uint64_t pixels = (uint64_t)src->width * src->height;
    uint64_t src_bytes = pixels * (src->format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 4);
    uint64_t dst_bytes = pixels * (dst->format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 4);
    vk_tex_transition(vk_cmd(), src, VK_IMAGE_LAYOUT_GENERAL);
    vk_tex_transition(vk_cmd(), dst, VK_IMAGE_LAYOUT_GENERAL);
    vk_full_barrier(vk_cmd());
    VkSpan out = vk_readback(src_bytes + dst_bytes);
    VkBufferImageCopy a = {.bufferOffset = 0, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                           .imageExtent = {src->width, src->height, 1}};
    VkBufferImageCopy b = {.bufferOffset = src_bytes, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                           .imageExtent = {dst->width, dst->height, 1}};
    vkCmdCopyImageToBuffer(vk_cmd(), src->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &a);
    vkCmdCopyImageToBuffer(vk_cmd(), dst->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &b);
    renderer_flush();

    char path[256];
    snprintf(path, sizeof path, "build/hdr_raw_frame_%llu.bin", (unsigned long long)frame);
    FILE *f = fopen(path, "wb");
    if (!f) { LOG("[hdr-raw] frame %llu could not open %s\n", (unsigned long long)frame, path); return; }
    const char magic[8] = {'X','C','D','E','H','D','R','1'};
    const uint32_t fields[5] = {1, (uint32_t)src->format, (uint32_t)dst->format, src->width, src->height};
    const uint64_t sizes[2] = {src_bytes, dst_bytes};
    bool ok = fwrite(magic, sizeof magic, 1, f) == 1 && fwrite(fields, sizeof fields, 1, f) == 1 &&
              fwrite(sizes, sizeof sizes, 1, f) == 1 && fwrite(out.ptr, 1, src_bytes + dst_bytes, f) == src_bytes + dst_bytes;
    fclose(f);
    if (ok) LOG("[hdr-raw] frame %llu wrote %s: %ux%u Vulkan formats %d -> %d (input bytes then output bytes)\n",
                (unsigned long long)frame, path, src->width, src->height, src->format, dst->format);
    else LOG("[hdr-raw] frame %llu failed writing %s\n", (unsigned long long)frame, path);
}

static bool nan_check_now(void) {
    static long every = -2;
    if (every == -2) every = getenv("XCDE_CHECK_NAN") ? atol(getenv("XCDE_CHECK_NAN")) : 0;
    return every > 0 && renderer_present_count() % (uint64_t)every == 0;
}
static uint64_t half_bad(uint16_t h) { return (h & 0x7C00) == 0x7C00; }
static void nan_scan(TexBackend *b, VkFormat f, int slot) {
    uint32_t bpp = f == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : f == VK_FORMAT_R32G32B32A32_SFLOAT ? 16 : f == VK_FORMAT_R32G32_SFLOAT ? 8 :
                   f == VK_FORMAT_R16G16_SFLOAT || f == VK_FORMAT_R32_SFLOAT || f == VK_FORMAT_B10G11R11_UFLOAT_PACK32 ? 4 :
                   f == VK_FORMAT_R16_SFLOAT ? 2 : 0;
    if (!bpp || !b || !b->image || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) return;
    uint32_t w = b->width, h = b->height;
    VkCommandBuffer cb = vk_cmd();
    vk_tex_transition(cb, b, VK_IMAGE_LAYOUT_GENERAL);
    vk_full_barrier(cb);
    VkSpan out = vk_readback((uint64_t)w * h * bpp);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
    vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    uint64_t bad = 0, first = ~0ull;
    const uint8_t *p = out.ptr;
    for (uint64_t i = 0; i < (uint64_t)w * h; i++) {
        bool x = false;
        if (bpp == 8 && f == VK_FORMAT_R16G16B16A16_SFLOAT) { const uint16_t *q = (const uint16_t *)(p + i * 8); x = half_bad(q[0]) | half_bad(q[1]) | half_bad(q[2]) | half_bad(q[3]); }
        else if (f == VK_FORMAT_R16G16_SFLOAT) { const uint16_t *q = (const uint16_t *)(p + i * 4); x = half_bad(q[0]) | half_bad(q[1]); }
        else if (f == VK_FORMAT_R16_SFLOAT) x = half_bad(*(const uint16_t *)(p + i * 2));
        else if (f == VK_FORMAT_B10G11R11_UFLOAT_PACK32) {
            uint32_t v = *(const uint32_t *)(p + i * 4);
            x = ((v >> 6) & 31) == 31 || ((v >> 17) & 31) == 31 || ((v >> 27) & 31) == 31;
        } else {
            const uint32_t *q = (const uint32_t *)(p + i * bpp);
            for (uint32_t k = 0; k < bpp / 4; k++) x |= (q[k] & 0x7F800000u) == 0x7F800000u;
        }
        if (x) { bad++; if (first == ~0ull) first = i; }
    }
    static int lines;
    if (bad && lines++ < 400)
        LOG("[check-nan] frame %llu pass %d target %d %ux%u vkfmt %d: %llu NaN/Inf texels (%.3f%%), first at %llu,%llu\n",
            (unsigned long long)renderer_present_count(), pass_no_in_frame, slot, w, h, (int)f, (unsigned long long)bad,
            100.0 * bad / ((double)w * h), (unsigned long long)(first % w), (unsigned long long)(first / w));
}

// [XCDE] #7: colour attachments that this pass's draws also sample are in ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT inside
// rendering and GENERAL outside it, as VK_EXT_attachment_feedback_loop_layout requires. Sampling a GENERAL attachment
// while writing it is undefined: on AMD it lets the sampler read compressed/unresolved colour (the 1-2 px coloured
// dots on rocks and walls). The transitions also order earlier writes before the reads.
static TexBackend *pass_feedback[8];
static uint32_t pass_nfeedback;
static uint32_t current_feedback_mask;
static uint32_t draw_feedback_mask;  // colour attachments sampled through the feedback layout by the current draw
static uint32_t pass_att_sampled_mask;  // colour attachments also sampled by the opening draw (keep GENERAL)
static bool pass_depth_sampled;         // depth attachment also sampled by the opening draw (keep GENERAL)
static void feedback_layout(bool enter) {
    if (!pass_nfeedback) return;
    VkImageMemoryBarrier2 b[8];
    for (uint32_t i = 0; i < pass_nfeedback; i++) {
        TexBackend *t = pass_feedback[i];
        VkImageLayout old_l = enter ? (t->cur_layout ? t->cur_layout : VK_IMAGE_LAYOUT_GENERAL)
                                    : VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT;
        VkImageLayout new_l = enter ? VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT : VK_IMAGE_LAYOUT_GENERAL;
        b[i] = (VkImageMemoryBarrier2){.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_MEMORY_READ_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
            .oldLayout = old_l, .newLayout = new_l,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = t->image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, t->levels, 0, VK_REMAINING_ARRAY_LAYERS}};
        t->cur_layout = new_l;
    }
    VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = pass_nfeedback, .pImageMemoryBarriers = b};
    vkCmdPipelineBarrier2(vk_cmd(), &d);
}
static void vk_end_pass_at(int line);
void vk_end_pass(void) { vk_end_pass_at(0); }
#define vk_end_pass() vk_end_pass_at(__LINE__)
static bool pass_untracked;  // (T162 part 2, below)
static bool pass_is_discard;  // [XCDE] Perf: active pass is attachment-less rasterizer-discard (skinning/SSBO writer)
static void vk_end_pass_at(int line) {
    pass_untracked = true;  // [XCDE] T162 part 2 (the two tracked enders clear it after the call)
    if (!in_pass) return;
    if (prof && line < 16384) prof_end_line[line]++;
    oq_end(vk_cmd());  // [XCDE] T139
    if (g_gpuprof_frame && getenv("XCDE_GPUPROF_PASS_END")) gp_mark(vk_cmd(), "  (end of the pass's draws)");
    vkCmdEndRendering(vk_cmd());
    if (g_gpuprof_frame && getenv("XCDE_GPUPROF_PASS_END")) gp_mark(vk_cmd(), "  (after the pass: store, then until the next mark)");
    in_pass = false;
    pass_is_discard = false;
    feedback_layout(false);  // [XCDE] #7
    pass_nfeedback = 0;
    if (xsh_dirty_any) xsh_flush_dirty(vk_cmd());  // [XCDE] Phase 2B: what the pass that just ended deferred
    TexBackend *precise = pass_hdr_precise;
    pass_hdr_precise = NULL;
    if (precise) vk_hdr_precision_end(vk_cmd(), precise, pass_dbg_rt);
    // [XCDE] T213 / #168: the first pass this frame that composited the jittered 3D scene into the presented image
    // (the HUD follows). Waits until the scene has actually reached the presented image so 3D menus that draw stale
    // field HUD or a blurred backdrop before the 3D scene target do not snapshot before the 3D model is composited.
    if (pass_dbg_rt && pass_dbg_rt->presented && tmp_enabled() &&
        xcde_tmp_hud_snap_ready(tmp_provenance_on(), tmp_scene_frame, tmp_presented_scene_frame, renderer_present_count())) {
        vk_tex_transition(vk_cmd(), pass_dbg_rt, VK_IMAGE_LAYOUT_GENERAL);
        tmp_hud_snapshot(vk_cmd(), precise ? precise : pass_dbg_rt, vk_hdr_scene_is_pq(pass_dbg_rt));
    }
    if (renderer_present_count() != pass_frame_seen) { pass_frame_seen = renderer_present_count(); pass_no_in_frame = 0; }
    pass_no_in_frame++;
    if (hdr_ui_scene_pending) {
        if (hdr_ui_scene_frame != renderer_present_count()) {
            LOG("[hdr-ui] pre-UI target was not ended before frame advanced (target %p)\n", (void *)hdr_ui_scene_target);
            hdr_ui_scene_pending = false;
            hdr_ui_scene_target = NULL;
        } else if (hdr_ui_scene_target == pass_dbg_rt) {
            vk_hdr_ui_capture_scene(vk_cmd(), hdr_ui_scene_target);
            hdr_ui_scene_pending = false;
            hdr_ui_scene_target = NULL;
        }
    }
    if (hdr_raw_pending) {
        if (hdr_raw_output == pass_dbg_rt) {
            hdr_raw_dump(hdr_raw_input, precise ? precise : pass_dbg_rt, hdr_raw_frame);
            hdr_raw_pending = false;
            hdr_raw_input = hdr_raw_output = NULL;
        } else if (renderer_present_count() != hdr_raw_frame) {
            LOG("[hdr-raw] frame %llu skipped: target pass did not end in that frame\n", (unsigned long long)hdr_raw_frame);
            hdr_raw_pending = false;
            hdr_raw_input = hdr_raw_output = NULL;
        }
    }
    if (nan_check_now())  // [XCDE] T152
        for (int i = 0; i < 8; i++) if (pass_tb[i]) nan_scan(pass_tb[i], pass_tb_fmt[i], i);
    if (g_debug_frame && pass_dbg_rt) vk_debug_save_pass(pass_dbg_rt);
    {   // [XCDE] T119: XCDE_PASS_HASH=<from>:<to>: hash of each pass's colour target in those presented frames
        static long from = -2, to;
        static uint64_t ph_frame = ~0ull;
        static int ph_no;
        if (from == -2) { from = -1; const char *e = getenv("XCDE_PASS_HASH"); if (e) sscanf(e, "%ld:%ld", &from, &to); }
        uint64_t f = renderer_present_count();
        if (from >= 0 && (long)f >= from && (long)f <= to && pass_dbg_rt) {
            if (f != ph_frame) { ph_frame = f; ph_no = 0; }
            char label[64];
            snprintf(label, sizeof label, "#f%llu p%03d", (unsigned long long)f, ph_no++);
            renderer_save_texture_tex(pass_dbg_rt, label);
        }
    }
}

static uint32_t level_extent(uint32_t v, uint32_t lv) { v >>= lv; return v ? v : 1; }

// [XCDE] T162: barriers between render passes only where something depends on what came before. Every pass used to
// start with a full barrier (all commands -> all commands): ~155 a frame in the field, each one draining the GPU
// (measured: without them GPU busy -35 %). Now each image remembers the barrier epoch of its last write as an attachment
// and its last sampling. A pass that directly follows another pass gets:
//   - a full barrier when anything untracked happened since the last one (the pass was ended by a copy, clear, dispatch,
//     memory-writing draw, the game's own barrier, a new command buffer...: pass_dirty), when aliased textures exist,
//     when a draw samples an image written since the last barrier (pass_hazard), or when an attachment was sampled
//     since then (write after read);
//   - an attachment-only barrier (attachment output -> attachment load / tests) when it reuses an attachment written
//     since the last barrier (e.g. the same depth buffer in the next pass): vertex work may overlap;
//   - none when its attachments and textures are untouched since the last barrier.
// LARECOMP_VK_PASS_BARRIER=full: a full barrier before every pass as before.
static int naliases;  // (defined with the alias table below)
static uint32_t pass_epoch = 1, att_epoch = 1;  // bumped by full barriers / by any barrier between passes
static bool pass_dirty = true, pass_hazard;
// [XCDE] T162 part 2: guest memory (the imported heap) on the GPU. ~80 % of the full barriers left were passes ended by
// a memory-writing draw (grass transform feedback / skinning-palette writers, ~54 a frame) or by the game's own
// barrier (~77 a frame). Those two are tracked instead of "anything may have happened": stores since the last barrier
// (mem_wr: stages that wrote), reads (mem_rd: vertex / index fetch always, shader stages that read the heap), and the
// stages of a memory-writing draw about to start (pre_wr: write after read, T136). The barrier then covers only those
// stages (plus attachments as before), so fragment work of the previous passes keeps running under the next vertex
// work. Everything else that ends a pass (copies, clears, dispatches, submissions...) still means a full barrier.
static VkPipelineStageFlags2 mem_rd, mem_wr, pre_wr;
static bool pass_untracked = true;  // the open pass was ended by something other than the two cases above
// XCDE_MEM_BARRIER=<bits> (debugging; default 7): 1 passes ended by memory-writing draws tracked, 2 passes ended by the
// game's barrier tracked, 4 narrow barrier before memory-writing draws; 0 = as T162 part 1
static int mem_track_mode(void) {
    static int m = -1;
    if (m < 0) { const char *e = getenv("XCDE_MEM_BARRIER"); m = e ? atoi(e) : 7; }
    return m;
}
uint64_t stat_bar_mem;
uint64_t stat_bar_full, stat_bar_att, stat_bar_none;  // (VK_PROF: barriers at pass starts by kind)
uint64_t stat_bar_why[6];  // (full ones: pass ended by something else, dirty, sampling hazard, aliases, forced, write after read)

static void att_barrier(VkCommandBuffer cb) {
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                           .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                                           VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                           .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                           .dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                                           VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                           .dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                                            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
}

#define MEM_READ_STAGES (VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT | \
                         VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | \
                         VK_PIPELINE_STAGE_2_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | \
                         VK_PIPELINE_STAGE_2_TRANSFER_BIT)

// guest memory written since the last barrier -> any later read or write of it; reads since then -> the memory-writing
// draw that starts next (write after read); with_att: the attachment barrier too
static void mem_barrier(VkCommandBuffer cb, bool with_att) {
    static int scoped = -1;
    if (__builtin_expect(scoped < 0, 0)) {
        const char *e = getenv("XCDE_MEM_BAR_SCOPED");
        scoped = (!e || atoi(e) != 0) ? 1 : 0;
    }
    VkMemoryBarrier2 mb[2];
    int n = 0;
    VkPipelineStageFlags2 read_stages = scoped
        ? (VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT |
           VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
           VK_PIPELINE_STAGE_2_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT)
        : MEM_READ_STAGES;
    VkAccessFlags2 src_ac = !mem_wr ? 0 : (scoped ? VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT : VK_ACCESS_2_MEMORY_WRITE_BIT);
    VkAccessFlags2 dst_ac = !mem_wr ? 0 : (scoped
        ? (VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_INDEX_READ_BIT |
           VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT)
        : (VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT));
    VkPipelineStageFlags2 src = mem_wr | (pre_wr ? mem_rd : 0), dst = (mem_wr ? read_stages : 0) | pre_wr;
    mb[n++] = (VkMemoryBarrier2){.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = src,
                                 .srcAccessMask = src_ac, .dstStageMask = dst, .dstAccessMask = dst_ac};
    if (with_att)
        mb[n++] = (VkMemoryBarrier2){.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                                     .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                                                     VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                                     .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                                     .dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                                                     VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                                     .dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                                                      VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = (uint32_t)n, .pMemoryBarriers = mb};
    vkCmdPipelineBarrier2(cb, &di);
    if (pre_wr) mem_rd = 0;  // (ordered before everything after: dst covers every reading stage when mem_wr, else pre_wr)
    mem_wr = 0;
}

// [XCDE] T162 part 3: a sampling hazard (an image written as an attachment since the last full barrier is sampled
// now) or a write after read (an attachment sampled since then is written now) when nothing untracked happened:
// graphics stages only - attachment output and the shader stages (plus guest memory as in mem_barrier). Transfers,
// compute and host work are untouched (anything of theirs since the last barrier would have meant a full barrier).
static void gfx_barrier(VkCommandBuffer cb) {
    const VkPipelineStageFlags2 att = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                                      VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                                sh = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_GEOMETRY_SHADER_BIT |
                                     VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                           .srcStageMask = att | sh | mem_wr | mem_rd,
                           .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | (mem_wr ? VK_ACCESS_2_MEMORY_WRITE_BIT : 0),
                           .dstStageMask = att | sh | MEM_READ_STAGES,
                           .dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT |
                                            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
                                            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                                            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                            (mem_wr ? VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT : 0)};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
}
uint64_t stat_bar_gfx;

static bool dedup_barriers_on(void) {
    static int on = -1;
    if (__builtin_expect(on < 0, 0)) {
        const char *e = getenv("XCDE_DEDUP_BARRIERS");
        on = !(e && *e == '0');
    }
    return on != 0;
}

static bool att_subresource_overlap(const TexBackend *b, const NvnTextureView *v, uint8_t has_v) {
    if (b->w_att_overflow) return true;
    uint32_t lv = has_v && (v->setmask & 1) ? v->base_level : 0;
    uint32_t ly = has_v && (v->setmask & 2) ? v->min_layer : 0;
    if (lv >= 16) return true;
    if (b->w_att_all & (1u << lv)) return true;
    if (ly >= 64) return b->w_att_mask[lv] != 0;
    return (b->w_att_mask[lv] & (1ull << ly)) != 0;
}

static void pass_barrier(VkCommandBuffer cb, bool was_in_pass, bool is_discard) {
    static int full_always = -1, gfx_on = -1;
    if (full_always < 0) { const char *e = getenv("LARECOMP_VK_PASS_BARRIER"); full_always = e && !strcmp(e, "full"); }
    if (gfx_on < 0) { const char *e = getenv("XCDE_GFX_BARRIER"); gfx_on = !(e && *e == '0'); }  // (0: full ones there, as part 2)
    int mt = mem_track_mode();
    bool ended = !was_in_pass && pass_untracked;
    bool untracked = full_always || pass_dirty || ended || naliases || (!(mt & 4) && pre_wr);
    bool war = false, reuse = false;
    if (!untracked && !is_discard) {
        bool opt_lay = vk_optimal_layouts_on() && dedup_barriers_on();
        for (int i = 0; i < st.rt.ncolor && i < 8; i++) {
            if (!st.rt.color[i] || !st.rt.color[i]->backend) continue;
            TexBackend *b = st.rt.color[i]->backend;
            // [XCDE] Perf: if begin_pass() is about to transition b from SHADER_READ_ONLY_OPTIMAL -> COLOR_ATTACHMENT_OPTIMAL,
            // that VkImageMemoryBarrier2 already provides the exact VS|GS|FS|CS -> COLOR_ATTACHMENT_OUTPUT WAR dependency.
            bool war_trans = opt_lay && !b->has_storage && b->cur_layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL &&
                             !(g_vk.feedback_loop && (draw_feedback_mask & (1u << i)) && b->has_feedback) &&
                             !(pass_att_sampled_mask & (1u << i));
            if (b->r_epoch == pass_epoch) {
                if (!war_trans) war = true;
            } else if (!war_trans && b->w_att == att_epoch && att_subresource_overlap(b, &st.rt.cview[i], st.rt.has_cview[i])) {
                reuse = true;
            }
        }
        if (st.rt.depth && st.rt.depth->backend) {
            TexBackend *b = st.rt.depth->backend;
            bool war_trans = opt_lay && !b->has_storage && b->cur_layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL &&
                             !pass_depth_sampled && renderer_format_is_depth(st.rt.depth->format);
            if (b->r_epoch == pass_epoch) {
                if (!war_trans) war = true;
            } else if (!war_trans && b->w_att == att_epoch && att_subresource_overlap(b, &st.rt.dview, st.rt.has_dview)) {
                reuse = true;
            }
        }
    }
    int kind = 0;  // 0 none, 1 attachments, 2 full, 3 graphics (sampling hazard / write after read)
    if (untracked || ((pass_hazard || war) && !gfx_on)) {
        kind = 2;
        stat_bar_why[ended ? 0 : pass_dirty ? 1 : pass_hazard ? 2 : naliases ? 3 : war ? 5 : 4]++;
    } else if (pass_hazard || war) kind = 3;
    else if (reuse) kind = 1;
    if (kind == 2) { vk_full_barrier(cb); stat_bar_full++; }
    else if (kind == 3) { gfx_barrier(cb); stat_bar_gfx++; }
    else if (mem_wr || pre_wr) { mem_barrier(cb, kind == 1); stat_bar_mem++; }
    else if (kind == 1) { att_barrier(cb); stat_bar_att++; }
    else stat_bar_none++;
    if (kind) att_epoch++;  // (any barrier orders earlier attachment writes for attachment use)
    if (kind >= 2) { pass_epoch++; pass_dirty = false; mem_rd = mem_wr = 0; }  // (full / graphics: visible to sampling)
    pre_wr = 0;
    pass_hazard = false;
    pass_untracked = true;  // (until the two known enders say otherwise)
}

static void mark_att_subresource(TexBackend *b, const NvnTextureView *v, uint8_t has_v) {
    uint32_t lv = has_v && (v->setmask & 1) ? v->base_level : 0;
    uint32_t ly = has_v && (v->setmask & 2) ? v->min_layer : 0;
    b->w_epoch = pass_epoch;
    if (b->w_att != att_epoch) {
        b->w_att = att_epoch;
        memset(b->w_att_mask, 0, sizeof b->w_att_mask);
        b->w_att_all = 0;
        b->w_att_overflow = false;
    }
    if (lv >= 16) b->w_att_overflow = true;
    else if (ly >= 64) b->w_att_all |= (uint16_t)(1u << lv);
    else b->w_att_mask[lv] |= 1ull << ly;
}

// this pass's attachments: written from now on (after begin_pass resolved them: a first use creates the image there)
static void pass_mark_attachments(void) {
    for (int i = 0; i < st.rt.ncolor && i < 8; i++)
        if (st.rt.color[i] && st.rt.color[i]->backend)
            mark_att_subresource(st.rt.color[i]->backend, &st.rt.cview[i], st.rt.has_cview[i]);
    if (st.rt.depth && st.rt.depth->backend)
        mark_att_subresource(st.rt.depth->backend, &st.rt.dview, st.rt.has_dview);
}

static bool split_pending;  // (split_submit: submit at the next pass boundary)
static uint32_t split_since;
static uint64_t pass_seq_no;  // [XCDE] T220: counts begun passes
static uint8_t pass_dont_care_mask;  // [XCDE] colour attachments guaranteed overwritten by this pass's opening full-screen draw
static void begin_pass(void) {
    uint8_t dcm = pass_dont_care_mask;
    pass_dont_care_mask = 0;
    if (in_pass && !st.rt_dirty) return;
    pass_seq_no++;
    pass_hdr_hud = NULL;
    PendingClear pc = pending_clear;
    memset(&pending_clear, 0, sizeof pending_clear);
    bool was_in_pass = in_pass, untracked = pass_untracked;
    vk_end_pass();
    if (!was_in_pass) pass_untracked = untracked;  // (that call ended nothing: keep how the last pass ended)
    if (split_pending) {  // [XCDE] perf: the split submission goes here, where the game's pass ends anyway
        split_pending = false;
        split_since = 0;
        renderer_submit();
        was_in_pass = false;  // (a new command buffer: full barrier, as at any submission start)
    }
    if (dl_on == 2) renderer_flush();  // (LARECOMP_VK_DEVLOST_TRACE=2: each pass its own submission)
    static int discard_no_att = -1;
    if (__builtin_expect(discard_no_att < 0, 0)) {
        const char *e = getenv("XCDE_DISCARD_NO_ATT");
        discard_no_att = (!e || atoi(e) != 0) ? 1 : 0;
    }
    bool next_discard = discard_no_att && st.raster_discard && !pc.color_mask && !pc.depth && !pc.stencil;
    st.rt_dirty = false;
    VkCommandBuffer cb = vk_cmd();
    pass_barrier(cb, was_in_pass, next_discard);  // [XCDE] T162 (was: a full barrier before every pass)
    {
        NvnTexture *t0n = st.rt.ncolor ? st.rt.color[0] : NULL;
        dl_note("pass %d color %ux%u fmt %#x depth %p", st.rt.ncolor, t0n ? t0n->width : 0, t0n ? t0n->height : 0, t0n ? t0n->format : 0,
                (void *)st.rt.depth);
    }
    if (g_gpuprof_frame) {
        if (next_discard) {
            gp_mark(cb, "pass: discard (no attachments)");
        } else {
            NvnTexture *t0 = st.rt.ncolor ? st.rt.color[0] : NULL;
            gp_mark(cb, "pass: %d color %ux%u fmt %#x, depth %s", st.rt.ncolor, t0 ? t0->width : 0, t0 ? t0->height : 0,
                    t0 ? t0->format : 0, st.rt.depth ? "yes" : "no");
        }
    }
    if (next_discard) {
        pass_ncolor = 0;
        pass_samples = 1;
        pass_depth = pass_stencil = VK_FORMAT_UNDEFINED;
        memset(pass_tb, 0, sizeof pass_tb);
        pass_sx = pass_sy = 1;
        pass_w = pass_h = 16;
        st.pipe_gen = ++g_pipe_gen;
        VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {16, 16}}, .layerCount = 1};
        vkCmdBeginRendering(cb, &ri);
        ss_forget();
        in_pass = true;
        pass_is_discard = true;
        open_rt = st.rt;
        pass_dbg_rt = NULL;
        vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0; vp_wide = 0;
        stat_passes++;
        return;
    }
    VkRenderingAttachmentInfo ca[8], da = {0}, sa = {0};
    uint32_t w = 0, minw = UINT32_MAX, minh = UINT32_MAX;  // w: first attachment seen
    pass_ncolor = (uint32_t)st.rt.ncolor;
    pass_samples = 1;
    memset(pass_tb, 0, sizeof pass_tb);  // [XCDE] T152
    bool opt_lay_on = vk_optimal_layouts_on();
    for (int i = 0; i < st.rt.ncolor; i++) {
        NvnTexture *t = st.rt.color[i];
        ca[i] = (VkRenderingAttachmentInfo){.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        pass_color[i] = VK_FORMAT_UNDEFINED;
        if (!t) continue;
        if (i < 8 && t->backend) { pass_tb[i] = t->backend; pass_tb_fmt[i] = ((TexBackend *)t->backend)->format; }
        { extern void tmp_note_target(TexBackend *b); tmp_note_target(t->backend); }  // [XCDE] T228 (the game's velocity buffer)
        if (!t->backend || !((TexBackend *)t->backend)->gpu_owned) renderer_mark_gpu_owned(t);
        VkImageView v = vk_view(t, &st.rt.cview[i], st.rt.has_cview[i], true, TEXTYPE_2D);
        TexBackend *b = t->backend;
        if (!v) continue;
        bool fb_layout = g_vk.feedback_loop && (draw_feedback_mask & (1u << i)) && b->has_feedback;  // [XCDE] #7
        if (fb_layout) {
            bool seen = false;
            for (uint32_t k = 0; k < pass_nfeedback; k++) seen |= pass_feedback[k]->image == b->image;
            if (!seen && pass_nfeedback < 8) pass_feedback[pass_nfeedback++] = b;
        }
        bool opt_col = opt_lay_on && !fb_layout && !b->has_storage && !(pass_att_sampled_mask & (1u << i));
        ca[i].imageView = v;
        ca[i].imageLayout = fb_layout ? VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT
                          : opt_col   ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                                      : VK_IMAGE_LAYOUT_GENERAL;
        ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        bool fresh = (int)renderer_texture_level_fresh(t) | (int)renderer_texture_frame_fresh(t);  // both: each marks its state
        if (renderer_texture_first_write(t) || fresh) {
            ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            ca[i].clearValue.color.float32[3] = fresh ? 0.0f : 1.0f;
        }
        if (pc.color_mask & (1u << i)) {
            ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            ca[i].clearValue.color = pc.color[i];
        }
        if (ca[i].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD && (dcm & (1u << i)))
            ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        if (fb_regions && ca[i].loadOp != VK_ATTACHMENT_LOAD_OP_LOAD) feedback_forget_image(b->image);
        if (draw_hdr_hud && i == 0 && pass_ncolor == 1 && !fb_layout && !pc.color_mask) {
            TexBackend *layer = draw_hdr_hud;
            if (layer) {
                VkComponentMapping id = {0};
                ca[i].imageView = vk_image_view(layer, VK_IMAGE_VIEW_TYPE_2D, layer->format,
                                                0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
                ca[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                pass_hdr_hud = layer;
            }
        }
        pass_color[i] = st.rt.has_cview[i] && (st.rt.cview[i].setmask & 4) && vk_format(t->format) == b->format
                      ? vk_format(st.rt.cview[i].format) : b->format;
        if (i == 0 && pass_hdr_hud) pass_color[i] = pass_hdr_hud->format;
        if (draw_hdr_precise && i == 0 && !pass_hdr_hud && !fb_layout &&
            pass_color[i] == VK_FORMAT_R8G8B8A8_UNORM) {
            bool clear = ca[i].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR;
            pass_hdr_precise = vk_hdr_precision_begin(cb, b, !clear);
            VkComponentMapping id = {0};
            ca[i].imageView = vk_image_view(pass_hdr_precise, VK_IMAGE_VIEW_TYPE_2D,
                pass_hdr_precise->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
            ca[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            ca[i].loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
            pass_color[i] = pass_hdr_precise->format;
        }
        uint32_t lv = st.rt.has_cview[i] && (st.rt.cview[i].setmask & 1) ? st.rt.cview[i].base_level : 0;
        uint32_t ew = level_extent(b->width, lv), eh = level_extent(b->height, lv);
        if (!w) { renderer_texture_scale(t, &pass_sx, &pass_sy); w = ew; }
        if (ew < minw) minw = ew;
        if (eh < minh) minh = eh;
        pass_samples = b->samples;
    }
    {   // [XCDE] R1 (docs/history/plans/spec_lowend_gpu.md): trailing colour slots without an image are left out of the pass. They went
        // in as VK_NULL_HANDLE attachments - legal, but Intel's Windows driver crashes in vkCmdBeginRendering on them
        // (LASRecomp f4cb039 / letsgo-recomp 431f4da). Pipelines (k.ncolor) and clears follow pass_ncolor; an empty slot
        // before a used one stays (logged once). XCDE_KEEP_EMPTY_SLOTS=1: as before.
        static int keep = -1;
        if (keep < 0) keep = getenv("XCDE_KEEP_EMPTY_SLOTS") && atoi(getenv("XCDE_KEEP_EMPTY_SLOTS")) != 0;
        if (!keep) {
            uint32_t n0 = pass_ncolor;
            while (pass_ncolor && !ca[pass_ncolor - 1].imageView) pass_ncolor--;
            static int logged, trimmed;
            if (pass_ncolor != n0 && !trimmed++) LOG("[vk] trailing empty colour slots left out (first: %u -> %u)\n", n0, pass_ncolor);
            for (uint32_t i = 0; i < pass_ncolor && !logged; i++)
                if (!ca[i].imageView) { logged = 1; LOG("[vk] pass with an empty colour slot %u before a used one (kept)\n", i); }
        }
    }
    pass_depth = pass_stencil = VK_FORMAT_UNDEFINED;
    bool has_d = false, has_s = false;
    TexBackend *depth_tb = NULL;
    VkImageLayout depth_want = VK_IMAGE_LAYOUT_GENERAL;
    if (st.rt.depth) {
        if (!st.rt.depth->backend || !((TexBackend *)st.rt.depth->backend)->gpu_owned) renderer_mark_gpu_owned(st.rt.depth);
        VkImageView v = vk_view(st.rt.depth, &st.rt.dview, st.rt.has_dview, true, TEXTYPE_2D);
        TexBackend *b = st.rt.depth->backend;
        if (v && renderer_format_is_depth(st.rt.depth->format)) {
            depth_tb = b;
            bool opt_d = opt_lay_on && !b->has_storage && !pass_depth_sampled;
            depth_want = opt_d ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
            VkRenderingAttachmentInfo a = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = v,
                                           .imageLayout = depth_want, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                           .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
            if (b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) {
                da = a; has_d = true; pass_depth = b->format;
                if (pc.depth) { da.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; da.clearValue.depthStencil.depth = pc.dval; }
            }
            if (b->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) {
                sa = a; has_s = true; pass_stencil = b->format;
                if (pc.stencil) { sa.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; sa.clearValue.depthStencil.stencil = pc.sval; }
            }
            uint32_t lv = st.rt.has_dview && (st.rt.dview.setmask & 1) ? st.rt.dview.base_level : 0;
            uint32_t ew = level_extent(b->width, lv), eh = level_extent(b->height, lv);
            if (!w) { renderer_texture_scale(st.rt.depth, &pass_sx, &pass_sy); w = ew; }
            if (ew < minw) minw = ew;
            if (eh < minh) minh = eh;
            if (!pass_ncolor) pass_samples = b->samples;
        }
    }
    if (!w) { pass_sx = pass_sy = 1; minw = minh = 16; }
    pass_w = minw; pass_h = minh;
    st.pipe_gen = ++g_pipe_gen;
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {minw, minh}}, .layerCount = 1,
                          .colorAttachmentCount = pass_ncolor, .pColorAttachments = ca,
                          .pDepthAttachment = has_d ? &da : NULL, .pStencilAttachment = has_s ? &sa : NULL};
    if (__builtin_expect(g_debug_frame, 0) && getenv("XCDE_TRACE_VP")) LOG("[pass] begin renderArea %ux%u depth %p img %p view %p (%ux%u) ncolor %u\n", minw, minh, (void *)st.rt.depth, st.rt.depth ? (void *)((TexBackend *)st.rt.depth->backend)->image : NULL, (void *)da.imageView, st.rt.depth ? ((TexBackend *)st.rt.depth->backend)->width : 0, st.rt.depth ? ((TexBackend *)st.rt.depth->backend)->height : 0, pass_ncolor);
    if (__builtin_expect(g_watch_img != VK_NULL_HANDLE, 0)) {
        if (has_d && st.rt.depth && ((TexBackend *)st.rt.depth->backend)->image == g_watch_img) vk_watch(g_watch_img, "begin_pass (depth attachment)");
        for (uint32_t i = 0; i < pass_ncolor; i++) if (st.rt.color[i] && st.rt.color[i]->backend && ((TexBackend *)st.rt.color[i]->backend)->image == g_watch_img) vk_watch(g_watch_img, "begin_pass (COLOR attachment)");
    }
    pass_mark_attachments();  // [XCDE] T162
    {   // [XCDE] Perf: batch optimal attachment layout transitions right before vkCmdBeginRendering
        TexBackend *obs[9];
        VkImageLayout ols[9];
        uint32_t nobs = 0;
        for (uint32_t i = 0; i < pass_ncolor; i++) {
            if (!ca[i].imageView || !st.rt.color[i] || !st.rt.color[i]->backend) continue;
            if ((i == 0 && (pass_hdr_hud || pass_hdr_precise)) || ca[i].imageLayout == VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT) continue;
            TexBackend *tb = (TexBackend *)st.rt.color[i]->backend;
            if (tb->cur_layout != ca[i].imageLayout) { obs[nobs] = tb; ols[nobs] = ca[i].imageLayout; nobs++; }
        }
        if (depth_tb && depth_tb->cur_layout != depth_want) { obs[nobs] = depth_tb; ols[nobs] = depth_want; nobs++; }
        if (nobs) {
            for (uint32_t k = 0; k < nobs; k++)
                if (obs[k]->cur_layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) obs[k]->r_epoch = 0;
            vk_tex_transition_batch(cb, obs, ols, nobs);
        }
    }
    feedback_layout(true);  // [XCDE] #7
    if (pass_hdr_hud) vk_full_barrier(cb);
    vkCmdBeginRendering(cb, &ri);
    ss_forget();  // (whatever ran between the passes may have set its own state)
    in_pass = true;
    open_rt = st.rt;
    if (oq_counting) oq_begin(cb);  // [XCDE] T139: this pass's samples count toward the open counter
    pass_dbg_rt = st.rt.ncolor && st.rt.color[0] ? (TexBackend *)st.rt.color[0]->backend : NULL;
    if (pass_hdr_hud) pass_dbg_rt = pass_hdr_hud;
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0; vp_wide = 0;
    stat_passes++;
}

static void pass_size(int *w, int *h) {
    *w = *h = 0;
    for (int i = 0; i < st.rt.ncolor && !*w; i++)
        if (st.rt.color[i]) { *w = (int)st.rt.color[i]->width; *h = (int)st.rt.color[i]->height; }
    if (!*w && st.rt.depth) { *w = (int)st.rt.depth->width; *h = (int)st.rt.depth->height; }
    *w = (int)lroundf(*w * pass_sx);
    *h = (int)lroundf(*h * pass_sy);
}

static VkRect2D scissor_rect(void) {
    int w, h;
    pass_size(&w, &h);
    if (!w) return (VkRect2D){{0, 0}, {pass_w, pass_h}};
    int x = st.scissor[0][0], y = st.scissor[0][1], sw = st.scissor[0][2], sh = st.scissor[0][3];
    // [XCDE] GitHub #97: a widened UI draw whose guest scissor is the whole target is not held to the 16:9 box
    // (a smaller scissor - a scrolling list, a clipped panel - still maps into the box as before)
    if (vp_wide && st.rt.ncolor && st.rt.color[0] && x <= 0 && y <= 0 &&
        (int64_t)x + sw >= (int64_t)st.rt.color[0]->width && (int64_t)y + sh >= (int64_t)st.rt.color[0]->height)
        return (VkRect2D){{0, 0}, {(uint32_t)(w < (int)pass_w ? w : (int)pass_w), (uint32_t)(h < (int)pass_h ? h : (int)pass_h)}};
    if (vp_sx != 1 || vp_sy != 1 || vp_ox != 0 || vp_oy != 0) {
        double x0 = floor(x * (double)vp_sx + vp_ox), y0 = floor(y * (double)vp_sy + vp_oy);
        double x1 = ceil(((double)x + sw) * vp_sx + vp_ox), y1 = ceil(((double)y + sh) * vp_sy + vp_oy);
        if (sw >= 16384) x1 = 1e9;
        if (sh >= 16384) y1 = 1e9;
        if (x1 > 1e9) x1 = 1e9;
        if (y1 > 1e9) y1 = 1e9;
        x = (int)x0; y = (int)y0; sw = (int)(x1 - x0); sh = (int)(y1 - y0);
    }
    if (x < 0) { sw += x; x = 0; }
    if (y < 0) { sh += y; y = 0; }
    if (w > (int)pass_w) w = (int)pass_w;
    if (h > (int)pass_h) h = (int)pass_h;
    if (x >= w || y >= h) { x = y = 0; sw = sh = 0; }
    if (x + sw > w) sw = w - x;
    if (y + sh > h) sh = h - y;
    if (sw < 0) sw = 0;
    if (sh < 0) sh = 0;
    return (VkRect2D){{x, y}, {(uint32_t)sw, (uint32_t)sh}};
}

static void apply_scissor(void) {
    VkRect2D r = scissor_rect();
    if (!ss_need(SS_SC, !memcmp(&r, &ss.sc, sizeof r))) return;
    ss.sc = r;
    vkCmdSetScissor(vk_cmd(), 0, 1, &r);
}

// Metal convention (y up in NDC, origin top-left) through a negative-height viewport.
static void set_viewport(float x, float y, float w, float h, float zn, float zf) {
    if (w <= 0) w = 1;
    if (h == 0) h = 1;
    VkViewport vp = {x, y + h, w, -h, fminf(fmaxf(zn, 0), 1), fminf(fmaxf(zf, 0), 1)};
    if (!ss_need(SS_VP, !memcmp(&vp, &ss.vp, sizeof vp))) return;
    ss.vp = vp;
    if (g_debug_frame && getenv("XCDE_TRACE_VP")) LOG("[vp] set %.1f %.1f %.1f %.1f z %.2f..%.2f\n", vp.x, vp.y, vp.width, vp.height, vp.minDepth, vp.maxDepth);
    vkCmdSetViewport(vk_cmd(), 0, 1, &vp);
}

// ================================================================== clears
static VkPipelineLayout pc_layout(void) {  // push constants only (clears)
    static VkPipelineLayout l;
    if (!l) {
        VkPushConstantRange r = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1,
                                         .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &l));
    }
    return l;
}

static const VkDynamicState DYN[] = {
    VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
    VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
    VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
    VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
    VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
    VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE};
#define NDYN (sizeof DYN / sizeof DYN[0])
static const VkDynamicState DYN_EDS3[] = {
    VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
    VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
    VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
    VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
    VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
    VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE,
    VK_DYNAMIC_STATE_POLYGON_MODE_EXT, VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT,
    VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT, VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT};
#define NDYN_EDS3 (sizeof DYN_EDS3 / sizeof DYN_EDS3[0])

// Fixed-function state that isn't part of a pipeline is set explicitly on every bind (it persists across pipelines).
static void dyn_defaults(VkCommandBuffer cb) {
    vkCmdSetDepthBias(cb, 0, 0, 0);
    vkCmdSetDepthBiasEnable(cb, VK_FALSE);
    float bc[4] = {0, 0, 0, 0};
    vkCmdSetBlendConstants(cb, bc);
    vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFF);
    vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFF);
    vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
    vkCmdSetCullMode(cb, VK_CULL_MODE_NONE);
    vkCmdSetFrontFace(cb, VK_FRONT_FACE_COUNTER_CLOCKWISE);
    vkCmdSetPrimitiveTopology(cb, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    vkCmdSetDepthTestEnable(cb, VK_FALSE);
    vkCmdSetDepthWriteEnable(cb, VK_FALSE);
    vkCmdSetDepthCompareOp(cb, VK_COMPARE_OP_ALWAYS);
    vkCmdSetStencilTestEnable(cb, VK_FALSE);
    vkCmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP,
                      VK_COMPARE_OP_ALWAYS);
    vkCmdSetPrimitiveRestartEnable(cb, VK_FALSE);
}

typedef struct { uint64_t key; VkPipeline pipe; } PipeEnt;
#define CLEAR_TAB 256
static PipeEnt clear_tab[CLEAR_TAB];

static VkPipeline clear_pipeline(int index, int kind, uint32_t mask, bool depth, bool stencil) {
    uint64_t key = 0xcbf29ce484222325ull;
#define MIX(v) do { uint64_t v_ = (uint64_t)(v); for (int b_ = 0; b_ < 8; b_++) { key ^= (v_ >> (b_ * 8)) & 0xFF; key *= 0x100000001B3ull; } } while (0)
    MIX(index); MIX(kind); MIX(mask); MIX(depth); MIX(stencil); MIX(pass_ncolor); MIX(pass_depth); MIX(pass_stencil); MIX(pass_samples);
    for (uint32_t i = 0; i < pass_ncolor; i++) MIX(pass_color[i]);
    uint32_t slot = (uint32_t)key & (CLEAR_TAB - 1);
    for (int p = 0; p < CLEAR_TAB; p++, slot = (slot + 1) & (CLEAR_TAB - 1)) {
        if (clear_tab[slot].key == key) return clear_tab[slot].pipe;
        if (!clear_tab[slot].key) break;
    }
    char fsname[32];
    if (index >= 0) snprintf(fsname, sizeof fsname, "clear.frag.%c%d", kind == 1 ? 'i' : kind == 2 ? 'u' : 'f', index);
    else snprintf(fsname, sizeof fsname, "clear.frag.none");
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("clear.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader(fsname), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = (VkSampleCountFlagBits)pass_samples};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba[8] = {0};
    for (uint32_t i = 0; i < pass_ncolor; i++)
        if ((int)i == index) cba[i].colorWriteMask = mask & 0xF;
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .attachmentCount = pass_ncolor, .pAttachments = cba};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = NDYN, .pDynamicStates = DYN};
    VkPipelineRenderingCreateInfo rinfo = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = pass_ncolor,
                                           .pColorAttachmentFormats = pass_color, .depthAttachmentFormat = pass_depth,
                                           .stencilAttachmentFormat = pass_stencil};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rinfo, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = pc_layout()};
    VkPipeline p = VK_NULL_HANDLE;
    if (g_vk.feedback_loop) pi.flags |= VK_PIPELINE_CREATE_COLOR_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT;  // [XCDE] #7
    if (vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p) != VK_SUCCESS) LOG("[vk] clear pipeline failed\n");
    clear_tab[slot].key = key;
    clear_tab[slot].pipe = p;
    return p;
}

static bool fast_clear_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("XCDE_FAST_CLEAR");
        on = !(e && atoi(e) == 0);
    }
    return on != 0;
}

static bool clear_is_full_target(void) {
    uint32_t gw = 0, gh = 0;
    for (int i = 0; i < st.rt.ncolor && !gw; i++) {
        if (!st.rt.color[i]) continue;
        uint32_t lv = st.rt.has_cview[i] && (st.rt.cview[i].setmask & 1) ? st.rt.cview[i].base_level : 0;
        gw = level_extent(st.rt.color[i]->width, lv);
        gh = level_extent(st.rt.color[i]->height, lv);
    }
    if (!gw && st.rt.depth) {
        uint32_t lv = st.rt.has_dview && (st.rt.dview.setmask & 1) ? st.rt.dview.base_level : 0;
        gw = level_extent(st.rt.depth->width, lv);
        gh = level_extent(st.rt.depth->height, lv);
    }
    return gw > 0 && gh > 0 && st.scissor[0][0] <= 0 && st.scissor[0][1] <= 0 &&
           (int64_t)st.scissor[0][0] + st.scissor[0][2] >= (int64_t)gw &&
           (int64_t)st.scissor[0][1] + st.scissor[0][3] >= (int64_t)gh;
}

static bool try_fast_flush_clear(void) {
    // [XCDE] Elide 0-draw clear-only render passes when flushing pending_clear outside an open pass.
    // Uses direct vkCmdClearColorImage / vkCmdClearDepthStencilImage (no Begin/EndRendering or OQ toggle).
    static int on = -1;
    if (on < 0) { const char *e = getenv("XCDE_FAST_FLUSH_CLEAR"); on = !(e && atoi(e) == 0); }
    if (!on || !fast_clear_on() || in_pass || g_debug_frame || dl_on == 2) return false;
    PendingClear pc = pending_clear;
    // A render pass uses the minimum extent across all attachments, even
    // those not being cleared. Transfer clears always touch a whole level.
    uint32_t width = 0, height = 0;
    for (int i = 0; i <= st.rt.ncolor; i++) {
        bool depth = i == st.rt.ncolor;
        NvnTexture *t = depth ? st.rt.depth : st.rt.color[i];
        if (!t) continue;
        const NvnTextureView *v = depth ? (st.rt.has_dview ? &st.rt.dview : NULL)
                                    : (st.rt.has_cview[i] ? &st.rt.cview[i] : NULL);
        // Inspect only existing images. Looking one up for rendering can
        // change ownership even if this attachment isn't actually cleared.
        const TexBackend *b = t->backend;
        if (!b || !b->image || b->samples > 1 || b->base_type == VK_IMAGE_VIEW_TYPE_3D ||
            renderer_format_is_depth(t->format) != depth) return false;
        if (v && (v->setmask & 4) && vk_format(v->format) != b->format) return false;
        uint32_t lv = v && (v->setmask & 1) ? v->base_level : 0;
        uint32_t ly = v && (v->setmask & 2) ? v->min_layer : 0;
        if (lv >= b->levels || ly >= b->layers) return false;
        uint32_t w = level_extent(b->width, lv), h = level_extent(b->height, lv);
        if (width && (w != width || h != height)) return false;
        width = w; height = h;
    }
    if (pc.depth || pc.stencil) {
        NvnTexture *d = st.rt.depth;
        if (!d) return false;
        const TexBackend *b = d->backend;
        // Partial depth-only or stencil-only clear on a combined D+S image requires preserving the other aspect cleanly
        if ((b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) && (b->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) && (pc.depth != pc.stencil)) return false;
    }
    memset(&pending_clear, 0, sizeof pending_clear);
    VkCommandBuffer cb = vk_cmd();
    bool untracked = pass_untracked || pass_dirty || naliases;
    bool need_bar = untracked;
    for (int i = 0; i < 8; i++) {
        if (!(pc.color_mask & (1u << i)) || i >= st.rt.ncolor || !st.rt.color[i]) continue;
        TexBackend *b = (TexBackend *)st.rt.color[i]->backend;
        if (b->w_epoch == pass_epoch || b->r_epoch == pass_epoch || b->w_att == att_epoch) need_bar = true;
    }
    if ((pc.depth || pc.stencil) && st.rt.depth && st.rt.depth->backend) {
        TexBackend *b = (TexBackend *)st.rt.depth->backend;
        if (b->w_epoch == pass_epoch || b->r_epoch == pass_epoch || b->w_att == att_epoch) need_bar = true;
    }
    if (need_bar) {
        VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                               .srcStageMask = untracked ? VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT
                                                         : VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                               .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_MEMORY_READ_BIT,
                               .dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                               .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT};
        VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
        vkCmdPipelineBarrier2(cb, &di);
    }
    for (int i = 0; i < 8; i++) {
        if (!(pc.color_mask & (1u << i)) || i >= st.rt.ncolor || !st.rt.color[i]) continue;
        NvnTexture *t = st.rt.color[i];
        TexBackend *b = (TexBackend *)t->backend;
        renderer_mark_gpu_owned(t);
        (void)renderer_texture_first_write(t);
        (void)renderer_texture_level_fresh(t);
        (void)renderer_texture_frame_fresh(t);
        uint32_t lv = st.rt.has_cview[i] && (st.rt.cview[i].setmask & 1) ? st.rt.cview[i].base_level : 0;
        uint32_t ly = st.rt.has_cview[i] && (st.rt.cview[i].setmask & 2) ? st.rt.cview[i].min_layer : 0;
        if (lv >= b->levels) lv = 0;
        if (ly >= b->layers) ly = 0;
        VkImageSubresourceRange sub = {VK_IMAGE_ASPECT_COLOR_BIT, lv, 1, ly, 1};
        vk_tex_transition(cb, b, VK_IMAGE_LAYOUT_GENERAL);
        vkCmdClearColorImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, &pc.color[i], 1, &sub);
        b->w_epoch = pass_epoch;
        b->w_att = att_epoch;
    }
    if ((pc.depth || pc.stencil) && st.rt.depth) {
        NvnTexture *d = st.rt.depth;
        TexBackend *b = (TexBackend *)d->backend;
        renderer_mark_gpu_owned(d);
        (void)renderer_texture_first_write(d);
        (void)renderer_texture_level_fresh(d);
        (void)renderer_texture_frame_fresh(d);
        uint32_t lv = st.rt.has_dview && (st.rt.dview.setmask & 1) ? st.rt.dview.base_level : 0;
        uint32_t ly = st.rt.has_dview && (st.rt.dview.setmask & 2) ? st.rt.dview.min_layer : 0;
        if (lv >= b->levels) lv = 0;
        if (ly >= b->layers) ly = 0;
        VkImageAspectFlags asp = (pc.depth && (b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) |
                                 (pc.stencil && (b->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        VkImageSubresourceRange sub = {asp, lv, 1, ly, 1};
        VkClearDepthStencilValue dsv = {pc.dval, pc.sval};
        vk_tex_transition(cb, b, VK_IMAGE_LAYOUT_GENERAL);
        vkCmdClearDepthStencilImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, &dsv, 1, &sub);
        b->w_epoch = pass_epoch;
        b->w_att = att_epoch;
    }
    // Make transfer clear visible to subsequent graphics/attachment stages without a full ALL_COMMANDS stall
    {
        VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                               .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                               .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                               .dstStageMask = VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT,
                               .dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
                                                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT};
        VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
        vkCmdPipelineBarrier2(cb, &di);
    }
    stat_clear_saved++;
    return true;
}

static void clear(int index, int kind, const void *color, uint32_t mask, bool depth, float dval, bool stencil, uint32_t sval,
                  uint32_t smask) {
    bool simple = (index < 0 || (mask & 0xF) == 0xF) && (!stencil || (smask & 0xFF) == 0xFF);
    if (fast_clear_on() && (!in_pass || st.rt_dirty) && simple && clear_is_full_target()) {
        if (index >= 0) {
            if (index >= st.rt.ncolor || !st.rt.color[index]) return;
            pending_clear.color_mask |= 1u << index;
            memcpy(&pending_clear.color[index], color, 16);
        }
        if (depth && st.rt.depth && renderer_format_is_depth(st.rt.depth->format)) {
            pending_clear.depth = true;
            pending_clear.dval = dval;
        }
        if (stencil && st.rt.depth && renderer_format_has_stencil(st.rt.depth->format)) {
            pending_clear.stencil = true;
            pending_clear.sval = sval;
        }
        return;
    }
    begin_pass();
    VkCommandBuffer cb = vk_cmd();
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0; vp_wide = 0;
    VkRect2D rect = scissor_rect();
    if (!rect.extent.width || !rect.extent.height) return;
    if (index >= 0 && (index >= (int)pass_ncolor || pass_color[index] == VK_FORMAT_UNDEFINED)) return;
    if (simple) {
        VkClearAttachment a[2];
        uint32_t n = 0;
        if (index >= 0) {
            a[n] = (VkClearAttachment){.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .colorAttachment = (uint32_t)index};
            memcpy(a[n].clearValue.color.float32, color, 16);
            n++;
        }
        VkImageAspectFlags dsa = (depth && pass_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (stencil && pass_stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        if (dsa) a[n++] = (VkClearAttachment){.aspectMask = dsa, .clearValue.depthStencil = {dval, sval}};
        VkClearRect cr = {rect, 0, 1};
        if (n) vkCmdClearAttachments(cb, n, a, 1, &cr);
        return;
    }
    VkPipeline p = clear_pipeline(index, kind, mask, depth, stencil);
    if (!p) return;
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    ss_forget();  // (its own pipeline and state: the next draw sets everything again)
    dyn_defaults(cb);
    if (depth) { vkCmdSetDepthTestEnable(cb, VK_TRUE); vkCmdSetDepthWriteEnable(cb, VK_TRUE); }
    if (stencil) {
        vkCmdSetStencilTestEnable(cb, VK_TRUE);
        vkCmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE,
                          VK_COMPARE_OP_ALWAYS);
        vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, smask);
        vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, sval);
    }
    int w, h;
    pass_size(&w, &h);
    VkViewport vp = {0, 0, (float)(w ? w : (int)pass_w), (float)(h ? h : (int)pass_h), 0, 1};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &rect);
    float pc[8] = {0};
    if (color) memcpy(pc, color, 16);
    pc[4] = dval;
    vkCmdPushConstants(cb, pc_layout(), VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
    vkCmdDraw(cb, 3, 1, 0, 0);
}

// ================================================================== programs
#define MAX_BIND 96
#define CLUSTERED_LIGHT_FS_HASH 0xfb48fdd184e13d08ull
// [XCDE] T-CLIFF-BATCH: these content-identified cliff programs use instanced
// vertex attributes, not InstanceIndex/PrimitiveID or shader memory side effects.
static bool cliff_program_known(const NvnProgram *np) {
    static const uint64_t pairs[][2] = {
        {0xc34f15891aaac80cull, 0x11da4a2af3065fbdull},
        {0x72ef96170d351f3aull, 0x3b4e3e20d272818aull},
        {0xc18e109999489476ull, 0x908fc1e8bb471902ull},
        {0x76c9aa8fe4d50168ull, 0x98e65f584ae0f904ull},
        {0x6828f5292e751f3aull, 0x43f073dbf7f3930eull},
        {0xe864e50bfe0a87a9ull, 0xf1958d10a7b81ce5ull},
    };
    if (np->stage_mask != 3) return false;
    for (unsigned i = 0; i < sizeof pairs / sizeof pairs[0]; i++)
        if (np->stages[0].code_hash == pairs[i][0] && np->stages[1].code_hash == pairs[i][1]) return true;
    return false;
}
typedef struct {
    ShaderInfo *vi, *fi;
    uint64_t code[2], cmax[2];  // translation inputs (copied: translated on the translator thread)
    uint64_t src[2], gsrc;      // [XCDE] T240: where the translator reads them (objects.c code_snapshot; code[] = the game's address, for logs)
    ShaderKey vkey, fkey;
    VkShaderModule vs, fs;
    ShaderInfo *gi;             // [XCDE] geometry stage (NULL without one): its key, code, module (descriptor set 2)
    ShaderKey gkey;
    uint64_t gcode, gcmax;
    VkShaderModule gs;
    bool no_fs;                 // [XCDE] the program has no fragment stage (depth-only passes): an empty one, no colour writes
    VkBindingInfo binds[MAX_BIND];
    int nbinds;
    uint8_t set_bind_idx[3][MAX_BIND];
    uint8_t set_bind_cnt[3];
    uint8_t set_has_special[3];
    int8_t push_set;
    VkDescriptorSetLayout set_layout[3];
    VkPipelineLayout layout;
    bool vs_uses_vid;
    enum { WRITER_UNKNOWN, WRITER_LINEAR, WRITER_SPARSE } point_writer;
    uint64_t writer_hash;  // [XCDE] point_writer_program's instruction fingerprint (cpu_writers.h picks a CPU body by it)
    const void *cpu_writer;  // [XCDE] cpu_writers.h: CwProgram run on the CPU instead of this point draw (NULL: GPU)
    bool has_images, has_image_writes, has_scaled_gather;
    _Atomic int state;  // 0 building, 1 ready, 2 failed
    // [XCDE] build-wait log: when it was asked for, its translation job started / got the translator / ended, its
    // compile ended (ns), the SPIR-V the disk cache didn't have, whether prewarm asked for it
    uint64_t t_new, t_x0, t_xl, t_x1, t_c1;
    uint8_t spv_new, prewarmed;
    uint64_t fs_code_hash;
    bool bloom_seed, bloom_prefilter, bloom_pyramid, bloom_downsample, bloom_tent, bloom_combine;
    bool cliff_candidate;  // [XCDE] T-CLIFF-BATCH: one of the content-identified cliff programs
    uint8_t gpu_cull_transform_attr;
    uint8_t gpu_cull_cb3_row;
    bool material_source, material_tried, vertex_translated, fragment_translated;
    enum {
        FEEDBACK_UNRECOGNIZED, FEEDBACK_PROJECTED_MATERIAL, FEEDBACK_PROJECTED_SURFACE, FEEDBACK_PROJECTED_DETAIL,
        FEEDBACK_PROJECTED_BOUNDS_ONLY,  // [XCDE] T-FB-BOUNDS: own-pixel reads (bounded copies), resolution kept
        FEEDBACK_PROJECTED_BOUNDS_ONLY2
    } projected_feedback;
    uint64_t feedback_filtered, feedback_checked;
    uint64_t own_pixel_feedback_mask;  // [XCDE] general own-pixel sampled slots for T-FB-BOUNDS (from ShaderInfo)
    VkShaderModule material_vs, material_fs;
    VkDescriptorSetLayout material_set;
    VkPipelineLayout material_layout;
    VkPipelineLayout bounds_layout;  // [XCDE] T-FB-BOUNDS: set 0 as the program's, set 1 the bounds buffer
    uint32_t fbb_copies, fbb_shared;  // [XCDE] T-FB-BOUNDS: its draws that took snapshots / could have shared an earlier one
    bool hdr_lut;
    bool hdr_menu_blur;
} Prog;

static VkPipelineLayout make_layout(Prog *p, int nsets, VkShaderStageFlags s0, VkShaderStageFlags s1) {
    memset(p->set_bind_cnt, 0, sizeof p->set_bind_cnt);
    memset(p->set_has_special, 0, sizeof p->set_has_special);
    for (int i = 0; i < p->nbinds; i++) {
        uint32_t s = p->binds[i].set;
        if (s < 3) {
            p->set_bind_idx[s][p->set_bind_cnt[s]++] = (uint8_t)i;
            if (p->binds[i].type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER &&
                (p->binds[i].binding == 18 || p->binds[i].binding == 19 ||
                 p->binds[i].binding == GMAP_BUFFER_INDEX || p->binds[i].binding == XFB_PARAM_INDEX))
                p->set_has_special[s] = 1;
        }
    }
    static int push_on = -1;
    if (push_on < 0) {
        const char *e = getenv("XCDE_PUSH_DESC");
        push_on = g_vk.push_descriptor && (!e || atoi(e) != 0);
    }
    p->push_set = -1;
    if (push_on) {
        if (nsets >= 2) {
            if (p->set_bind_cnt[1] > 0 && p->set_bind_cnt[1] <= g_vk.max_push_descriptors) p->push_set = 1;
            else if (p->set_bind_cnt[0] > 0 && p->set_bind_cnt[0] <= g_vk.max_push_descriptors) p->push_set = 0;
        } else if (p->set_bind_cnt[0] > 0 && p->set_bind_cnt[0] <= g_vk.max_push_descriptors) {
            p->push_set = 0;
        }
    }
    p->set_layout[0] = vk_set_layout_ex(p->binds, p->nbinds, 0, s0, p->push_set == 0);
    if (nsets > 1) p->set_layout[1] = vk_set_layout_ex(p->binds, p->nbinds, 1, s1, p->push_set == 1);
    if (nsets > 2) p->set_layout[2] = vk_set_layout_ex(p->binds, p->nbinds, 2, VK_SHADER_STAGE_GEOMETRY_BIT, false);  // [XCDE]
    VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = (uint32_t)nsets,
                                     .pSetLayouts = p->set_layout};
    VkPipelineLayout l;
    VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &l));
    return l;
}

static uint64_t hmix(uint64_t h, const void *p, size_t n);

static uint64_t glsl_projected_hash(const char *src) {
    // [XCDE] Hash the translated shader body after the translator prelude so edits to
    // glsl_prelude / glsl_fp16_* (e.g. #288) never invalidate projected_feedback recognition.
    // Seed with the pre-#288 prelude FNV-1a state so all five existing shader hashes keep matching.
    const char *p = strstr(src, "uint hpack3(");
    const char *nl = p ? strchr(p, '\n') : NULL;
    if (!nl) return hmix(0xcbf29ce484222325ull, src, strlen(src));
    const char *body = nl + 1;
    const char *img_ext = strstr(src, "GL_EXT_shader_image_load_formatted");
    const char *fp16_ext = strstr(src, "GL_EXT_shader_explicit_arithmetic_types_float16");
    const char *hw_h2f = strstr(src, "float h2f(uint h) { return unpackHalf2x16(h).x; }");
    bool any_img = img_ext && img_ext < body;
    bool native_fp16 = fp16_ext && fp16_ext < body;
    bool hw_fp16 = !native_fp16 && hw_h2f && hw_h2f < body;
    int kind = native_fp16 ? 2 : hw_fp16 ? 1 : 0;
    static const uint64_t seed[2][3] = {
        {0x8dcd04a9f684238full, 0x701bf36012c68333ull, 0x8cda0e1cba074486ull},
        {0xb2331ef83e6eb095ull, 0x7f6eed4f2fab9711ull, 0x7c3a32b68ef6f258ull},
    };
    return hmix(seed[any_img ? 1 : 0][kind], body, strlen(body));
}
static void save_glsl(const char *src, uint64_t addr, const char *suffix) {
    if (!getenv("LARECOMP_SAVE_MSL")) return;
    mkdir("build/glsl", 0755);
    char path[256];
    snprintf(path, sizeof path, "build/glsl/%llx_%s.glsl", (unsigned long long)addr, suffix);
    FILE *f = fopen(path, "w");
    if (f) { fputs(src, f); fclose(f); }
}

// [XCDE] T-BLOOM-PREFILTER (bloom_prefilter.h): matched by the guest program's code (the draw-time fragment
// hash), so every translated variant of it is replaced; the replacement source has its own SPIR-V cache identity.
static const char *bloom_prefilter_src(uint64_t code_hash, uint64_t code, uint64_t code_size) {
    static int mode = -1;
    if (mode < 0) { const char *e = getenv("XCDE_BLOOM_PREFILTER"); mode = e ? atoi(e) : 3; }
    if (!mode || !code) return NULL;
    if (code_hash != 0x1f401816221a2d5aull &&
        (code_size < 0x230 || hmix(1469598103934665603ull, (const void *)(uintptr_t)(code + 0x30), 0x200) != 0x2aa23b65117ab1a5ull))
        return NULL;
    static int reported;
    if (!__atomic_exchange_n(&reported, 1, __ATOMIC_RELAXED))
        LOG("[bloom] prefilter enabled%s\n", mode == 1 ? " (unweighted)" : mode == 3 ? " (weighted, max 4x4 taps)" : " (full-footprint, weighted)");
    if (mode == 3) return monado_bloom_prefilter_capped_glsl;
    return mode == 1 ? monado_bloom_prefilter_box_glsl : monado_bloom_prefilter_karis_glsl;
}

// [XCDE] T-WATER-BLOOM (bloom.h): the bloom chain's reconstruction (guest fragment program 0887965a4681061d) sums four
// bilinear taps at the corners uv +- cb3[1].zw. Around a small, very bright source those four separated lobes show as
// square / four-lobed halos (water highlights). The replacement keeps the authored radius, normalization and tint but
// fills the footprint with a normalized 3x3 tent. Matched by the guest code like the prefilter above, so every
// translated variant is replaced and the replacement has its own SPIR-V cache identity. XCDE_BLOOM_FILTER=0: original.
static const char *bloom_tent_src(uint64_t code) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("XCDE_BLOOM_FILTER"); on = !e || atoi(e) != 0; }
    if (!on || !code) return NULL;
    if (hmix(1469598103934665603ull, (const void *)(uintptr_t)(code + 0x30), 0x200) != 0x0887965a4681061dull) return NULL;
    static int reported;
    if (!__atomic_exchange_n(&reported, 1, __ATOMIC_RELAXED)) LOG("[bloom] normalized tent reconstruction enabled\n");
    return monado_bloom_tent_glsl;
}

// [XCDE] GitHub #178 / #125: native per-frame physical-resolution GTAO replacing the game's temporal SSAO
// (SLCT 85 raymarch -> SLCT 86 bilateral blur H/V -> SLCT 87 temporal resolve -> SLCT 88 composite).
// Eliminates Valak Mountain silhouette shimmer (Halton jitter vs TSSAO history) and temporal rope/railing trails
// while running at native physical resolution with the game's own gTEtc material mask. XCDE_GTAO=0: original TSSAO.
static const char *gtao_src(uint64_t code) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("XCDE_GTAO"); on = !e || atoi(e) != 0; }
    if (!on || !code) return NULL;
    uint64_t h = hmix(1469598103934665603ull, (const void *)(uintptr_t)(code + 0x30), 0x200);
    const char *src = NULL;
    int pass = 0;
    if (h == 0x8ba81f6c23a705c7ull || h == 0x5def0012e6637971ull) { src = monado_gtao_main_glsl; pass = 1; }
    else if (h == 0xf38cdb37598b7198ull) { src = monado_gtao_blur_h_glsl; pass = 2; }
    else if (h == 0x8099d6b500ed6aa1ull) { src = monado_gtao_blur_v_glsl; pass = 3; }
    else if (h == 0x866acd9025c66232ull || h == 0x9929fa09334fed79ull) { src = monado_gtao_pass_t2_glsl; pass = 4; }
    else if (h == 0x809136406d107f84ull || h == 0x155c5a7af5423219ull) { src = monado_gtao_pass_t3_glsl; pass = 5; }
    else if (h == 0xc840dee21051ce2full) { src = monado_gtao_composite_glsl; pass = 6; }
    if (src) {
        static int reported_mask;
        if (!(__atomic_fetch_or(&reported_mask, 1 << pass, __ATOMIC_RELAXED) & (1 << pass)))
            LOG("[gtao] pass %d (%016llx) enabled\n", pass, (unsigned long long)h);
    }
    return src;
}

// [XCDE] T-CHAR-LIGHT: the character deferred-lighting program (guest fragment program 72c2cb3f00, matched by the
// content hash of its code like the bloom replacements above) writes its lit colour above the frame's exposure clip
// point: in the Corridor of Silence (prison island, blue torch) the face/hair saturate to 255 — 11.6k clipped pixels
// against 1.3k for the whole environment, which matches the reference capture (1.3k) exactly. Its local (point light)
// gather comes out ~2.9x stronger than the same frame's environment budget (albedo 0.52 x irradiance 0.8 next to the
// torch), so that term is scaled.
//
// T264: only the LOCAL light gather is scaled, never the whole colour — scaling everything also dimmed the sun, and in
// the open world (daylight, the torches far away) that left the characters too dark (face R 71 -> 41 in the canyon
// capture). The program zeroes r41/r42/r43 at the light-loop prologue, sums one point light per iteration and adds the
// directional sun of cb3[13] as the last fma (guest pc 1548); the sum then becomes the Lambert/1-pi term
// (pc 1518..1598). The patch scales r41/r42/r43 right before the first epilogue instruction (guest pc 1518, multiplying
// the sun channel cb3[13][0]), so the sun keeps its value: in daylight the local sum is ~0 and the character renders
// exactly like the game (the capture is byte-identical to the unpatched build), while under the corridor's torches the
// local sum is nearly the whole colour, so the image matches the old whole-colour fix (mean |diff| 0.5/255 over the
// frame; face 157,121,99 vs 154,116,95). The factor went 0.35 -> 0.27 because the sun is no longer dimmed.
// XCDE_CHAR_LIGHT=<factor> sets the factor, XCDE_CHAR_LIGHT=1 keeps the game's values.
//
// GitHub #58 / #268: match the deferred character lighting epilogue structurally via char_light.h so every
// permutation (with fog for regular night/field scenes, and without fog for the epilogue space scene) is scaled
// consistently under structured CFG, switch CFG (XCDE_STRUCTURED_CFG=0), and annotated dumps (LARECOMP_SAVE_MSL=1).
// The patched source has its own SPIR-V cache identity; nothing else is touched.
static const char *char_light_src(uint64_t code, const char *src, char **out_patch) {
    static _Thread_local int init;
    static _Thread_local float scale = 0.27f;
    *out_patch = NULL;
    if (!init) { init = 1; const char *e = getenv("XCDE_CHAR_LIGHT"); if (e) scale = (float)atof(e); }
    if (!code || !src || !(scale > 0.0f) || scale == 1.0f) return src;
    int regs[3] = {-1, -1, -1};
    char *buf = xcde_char_light_patch(src, scale, regs);
    if (!buf) {
        if (hmix(1469598103934665603ull, (const void *)(uintptr_t)(code + 0x30), 0x200) == 0xe4e7bf3a80de7cf3ull) {
            static int dumped;
            if (!__atomic_exchange_n(&dumped, 1, __ATOMIC_RELAXED)) {
                FILE *df = fopen("build/char_live_fs.glsl", "wb");
                if (df) { fputs(src, df); fclose(df); }
                LOG("[char] local-light anchor not found: source dumped to build/char_live_fs.glsl\n");
            }
        }
        return src;
    }
    static int reported;
    if (__atomic_fetch_add(&reported, 1, __ATOMIC_RELAXED) < 8) {
        uint64_t h = hmix(1469598103934665603ull, (const void *)(uintptr_t)(code + 0x30), 0x200);
        LOG("[char] character local light scaled by %.6g (r%d/r%d/r%d, hash %016llx)\n",
            (double)scale, regs[0], regs[1], regs[2], (unsigned long long)h);
    }
    *out_patch = buf;
    return buf;
}

// [XCDE] GitHub #151: the game's temporal AA resolve (guest fragment program 72c28c9b00, content hash 871a2b06f3eef033;
// it runs whatever lib_nx.ini says about tmaa / AntiAliasing) reads the scene's neighbours at uv +- cb4[3].zw and the
// closest-depth velocity at uv + d * cb4[4].zw. The game sets both to one texel of its 1280x720 frame. With render
// scaling the textures have more texels but the offsets stay 1/1280, so at 3x the neighbourhood spans 3 pixels and the
// resolve blurs the image back to 720p detail - worst on the menus' close-up 3D characters (equipment, party), which
// came out softer at 4K than at 720p (mean gradient 6.3 vs 7.0; 7.7 with this patch). The offsets become one texel of
// the textures they are used on (t2 / t6 the scene colour, t1 the velocity), keeping the game's sign; at 1x that is
// the game's own value. XCDE_TMAA_TEXEL=0 keeps the game's offsets.
static const char *tmaa_texel_src(uint64_t code, const char *src, char **out_patch) {
    static int on = -1;
    *out_patch = NULL;
    if (on < 0) { const char *e = getenv("XCDE_TMAA_TEXEL"); on = !e || atoi(e) != 0; }
    if (!on || !code || !src) return src;
    if (hmix(1469598103934665603ull, (const void *)(uintptr_t)(code + 0x30), 0x200) != 0x871a2b06f3eef033ull) return src;
    static const struct { const char *from, *to; } rep[] = {
        {"as_f(cb4[3][2])", "(sign(as_f(cb4[3][2])) / float(textureSize(t2, 0).x))"},
        {"as_f(cb4[3][3])", "(sign(as_f(cb4[3][3])) / float(textureSize(t2, 0).y))"},
        {"as_f(cb4[4][2])", "(sign(as_f(cb4[4][2])) / float(textureSize(t1, 0).x))"},
        {"as_f(cb4[4][3])", "(sign(as_f(cb4[4][3])) / float(textureSize(t1, 0).y))"},
    };
    size_t n = strlen(src), cap = n + 1;
    int hits = 0;
    for (const char *q = src; (q = strstr(q, "as_f(cb4[")); q++) cap += 64;
    char *buf = malloc(cap), *o = buf;
    if (!buf) return src;
    for (const char *q = src; *q;) {
        size_t i = 0;
        for (; i < sizeof rep / sizeof rep[0]; i++) {
            size_t k = strlen(rep[i].from);
            if (!strncmp(q, rep[i].from, k)) { o += sprintf(o, "%s", rep[i].to); q += k; hits++; break; }
        }
        if (i == sizeof rep / sizeof rep[0]) *o++ = *q++;
    }
    *o = 0;
    if (hits < 6) {  // (the six neighbour taps and the velocity tap: a different translation is left alone)
        static int warned;
        if (!__atomic_exchange_n(&warned, 1, __ATOMIC_RELAXED)) LOG("[tmaa] texel offsets not found (%d): left as the game's\n", hits);
        free(buf);
        return src;
    }
    static int reported;
    if (!__atomic_exchange_n(&reported, 1, __ATOMIC_RELAXED)) LOG("[tmaa] resolve offsets follow the render scale (%d)\n", hits);
    *out_patch = buf;
    return buf;
}

// A debug override is accepted only when it is a regular file and the whole file can be read: fopen() can open a
// directory on some systems, and a failed seek/tell/short read used to become an empty shader override.
static char *read_glsl_override(const char *dir, unsigned long long addr, const char *stage, const char *label) {
    char path[512];
    int len = snprintf(path, sizeof path, "%s/%llx_%s.glsl", dir, addr, stage);
    if (len < 0 || (size_t)len >= sizeof path) return NULL;
    XcdeFileInfo fi;
    if (!xcde_utf8_file_info(path, &fi) || !fi.isreg) return NULL;
    FILE *f = xcde_utf8_fopen(path, "rb");
    if (!f) return NULL;
    char *buf = NULL;
    if (fseek(f, 0, SEEK_END) == 0) {
        long n = ftell(f);
        if (n >= 0 && (uint64_t)n == fi.size && fseek(f, 0, SEEK_SET) == 0) {
            buf = malloc((size_t)n + 1);
            if (buf && fread(buf, 1, (size_t)n, f) == (size_t)n) {
                buf[n] = 0;
                LOG("[vk] %s shader %llx replaced from %s\n", label, addr, path);
            } else {
                free(buf);
                buf = NULL;
            }
        }
    }
    fclose(f);
    return buf;
}

// These point shaders store only through VS storage slot 0. The linear ones
// write 48 bytes per vertex, and the sparse ones index records by an attribute.
// Match the whole instruction stream because guest code addresses can be reused.
static int point_writer_program(const Prog *p, uint64_t *fingerprint) {
    const size_t code_start = 0x80, longest = 0x658;
    const uint8_t *code = (const uint8_t *)(uintptr_t)p->src[0];
    uint64_t hash = 0xcbf29ce484222325ull;
    for (size_t pc = 8; pc <= longest && code_start + pc + 8 <= p->cmax[0]; pc += 8) {
        if (pc % 32 == 0) continue;
        uint64_t op;
        memcpy(&op, code + code_start + pc, sizeof op);
        hash = (hash ^ op) * 0x100000001b3ull;
        if (op == 0xe30000000007000full) {
            *fingerprint = hash;
            if (hash == 0x165feee59b4c1c04ull || hash == 0x5be66849d136331bull ||
                hash == 0xdd016930c1de30ddull || hash == 0xaf2ba617da69c592ull)
                return WRITER_LINEAR;
            if (hash == 0x86d12ff9ff8fe06aull || hash == 0x437e44ad2b1eaa0bull)
                return WRITER_SPARSE;
            break;
        }
    }
    return WRITER_UNKNOWN;
}

// Rigid instanced shaders transform a0 through three consecutive attributes
// and then through cb3 rows 3..6. Match each complete instruction body.
static uint8_t rigid_cull_program(const Prog *p, uint8_t *out_cb3_row) {
    if (out_cb3_row) *out_cb3_row = 3;
    const uint8_t *code = (const uint8_t *)(uintptr_t)p->src[0];
    if (!code || p->cmax[0] < 0x498 || p->vi->uses_gmem || p->vi->ntex || p->gi ||
        p->vkey.xfb_n || p->vkey.wide_ui || !(p->vi->cbuf_mask & (1u << 3))) return 0;
    uint64_t hash = 0xcbf29ce484222325ull;
    size_t available = p->cmax[0] - 0x88;
    for (size_t pc = 8; pc <= 0x568 && pc <= available; pc += 8) {
        if (pc % 32 == 0) continue;
        uint64_t op;
        memcpy(&op, code + 0x80 + pc, sizeof op);
        hash = (hash ^ op) * 0x100000001b3ull;
        if (op == 0xe30000000007000full) {
            if (hash == 0x79c85c0bbd645070ull) return 2;
            if (hash == 0x9b945fd542e21bf4ull) return 3;
            break;
        }
    }
    if (p->vi->rigid_cull_attr) {
        if (out_cb3_row) *out_cb3_row = p->vi->rigid_cull_cb3_row;
        return p->vi->rigid_cull_attr;
    }
    return 0;
}

// [XCDE] T-LIGHT-LIST: the game's deferred lighting (fs fb48fdd184e13d08, 1.13 ms of a 5.6 ms frame at 4K on an RX 6900
// XT) loops per pixel over its cluster's light list: a byte of light indices in guest memory (LDG through c0's storage
// table) and each light's constants from cb4 indexed by it. The translation loads both per lane, and their addresses come
// from the cluster, which is the same for nearly every pixel of a wave (clusters are tiles of the 720p grid; a wave
// covers a few of its pixels). Each such loop - its cursor a register added to a c0 storage base, its bound the
// register its counter is compared with - runs once per distinct (cursor, bound) of the wave, with both broadcast from
// the first lane still to go ("waterfall"): the compiler sees them wave-uniform and loads through the scalar unit. Same
// values, same order per pixel: the image is unchanged (screenshot difference within run-to-run noise). Banquet Hall: lighting 1.13 -> 0.88 ms, 177 ->
// 185 fps. (Not the loads' memory: copying the light lists into VRAM changed nothing - it is the per-lane loads. 35 of
// ~1,700 fragment shaders there have such loops; changed sources miss the precompiled SPIR-V once.) XCDE_LIGHT_LIST=0:
// as translated.
static const char LL_FOR[] = "  for (uint _lg = 0u; _lg < 100000u; _lg++) {\n";
static size_t ll_loop_end(const char *src, size_t at) {
    const char *b = strchr(src + at, '{');
    if (!b) return 0;
    int depth = 0;
    for (const char *q = b; *q; q++) {
        if (*q == '{') depth++;
        else if (*q == '}' && --depth == 0) return (size_t)(q + 1 - src);
    }
    return 0;
}
// the loop at src[k, end): its cursor and bound registers, or false when it is not a light-list loop
static bool ll_loop_regs(const char *src, size_t k, size_t end, unsigned *cur, unsigned *bound) {
    static const char sum[] = "{ uint64_t sum = uint64_t(r";
    const char *f = strstr(src + k, sum);
    if (!f || (size_t)(f - src) > k + 400 || (size_t)(f - src) >= end) return false;
    unsigned c, ctr, bd;
    int used = 0;
    if (sscanf(f + sizeof sum - 1, "%u) + uint64_t(cb0[%*u][0])%n", &c, &used) < 1 || !used) return false;
    const char *last = NULL;
    static const char cmp[] = "{ bool cmp = (r";
    for (const char *q = src + k; (q = strstr(q, cmp)) && (size_t)(q - src) < end; q++) last = q;
    if (!last || (size_t)(last - src) + 400 < end) return false;
    used = 0;
    if (sscanf(last + sizeof cmp - 1, "%u >= r%u); bool pp = true;%n", &ctr, &bd, &used) < 2 || !used) return false;
    // the counter starts at zero just before the loop (an optional "// pc" comment line between)
    size_t back = k > 200 ? k - 200 : 0;
    char zero[24];
    snprintf(zero, sizeof zero, "r%u = 0u;\n", ctr);
    const char *z = NULL;
    for (const char *q = src + back; (q = strstr(q, zero)) && (size_t)(q - src) < k; q++) z = q;
    if (!z) return false;
    for (const char *q = z + strlen(zero); q < src + k; q++) {
        if (*q == ' ' || *q == '\n') continue;
        if (q[0] == '/' && q[1] == '/') { const char *nl = strchr(q, '\n'); if (!nl || nl >= src + k) return false; q = nl; continue; }
        return false;
    }
    *cur = c;
    *bound = bd;
    return true;
}
static char *light_list_src(const char *src) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("XCDE_LIGHT_LIST"); on = !e || atoi(e) != 0; }
    if (!on || !strstr(src, LL_FOR)) return NULL;
    size_t n = strlen(src), cap = n * 2 + 4096, len = 0, pos = 0;
    char *out = NULL;
    int loops = 0;
    for (;;) {
        const char *f = strstr(src + pos, LL_FOR);
        if (!f) break;
        size_t k = (size_t)(f - src), end = ll_loop_end(src, k);
        if (!end) break;
        unsigned cur, bound;
        if (!ll_loop_regs(src, k, end, &cur, &bound)) {
            if (out) { memcpy(out + len, src + pos, end - pos); len += end - pos; }
            pos = end;
            continue;
        }
        if (!out) {
            out = malloc(cap);
            if (!out) return NULL;
            memcpy(out, src, pos);
            len = pos;
        }
        if (len + (k - pos) + (end - k) + 1024 > cap) {
            cap = (len + (k - pos) + (end - k) + 1024) * 2;
            char *o2 = realloc(out, cap);
            if (!o2) { free(out); return NULL; }
            out = o2;
        }
        memcpy(out + len, src + pos, k - pos);
        len += k - pos;
        len += (size_t)snprintf(out + len, cap - len,
            "  {  // [XCDE] T-LIGHT-LIST: one wave-uniform light list at a time\n"
            "  bool ll_done_ = false;\n"
            "  for (uint ll_i_ = 0u; ll_i_ < 128u; ll_i_++) {\n"
            "  if (!ll_done_) {\n"
            "    uint ll_c_ = subgroupBroadcastFirst(r%u), ll_b_ = subgroupBroadcastFirst(r%u);\n"
            "    if (r%u == ll_c_ && r%u == ll_b_) {\n"
            "    r%u = ll_c_;\n"
            "    r%u = ll_b_;\n", cur, bound, cur, bound, cur, bound);
        memcpy(out + len, src + k, end - k);
        len += end - k;
        len += (size_t)snprintf(out + len, cap - len,
            "\n    ll_done_ = true;\n    }\n  }\n  if (subgroupAll(ll_done_)) break;\n  }\n  }");
        pos = end;
        loops++;
    }
    if (!out) return NULL;
    if (len + (n - pos) + 256 > cap) {
        char *o2 = realloc(out, len + (n - pos) + 256);
        if (!o2) { free(out); return NULL; }
        out = o2;
    }
    memcpy(out + len, src + pos, n - pos + 1);
    // the vote / ballot extensions, after the #version line
    static const char ext[] = "#extension GL_KHR_shader_subgroup_vote : require\n#extension GL_KHR_shader_subgroup_ballot : require\n";
    char *nl = strchr(out, '\n');
    if (!nl || strncmp(out, "#version", 8) != 0) { free(out); return NULL; }
    size_t head = (size_t)(nl + 1 - out), total = strlen(out);
    char *fin = malloc(total + sizeof ext);
    if (!fin) { free(out); return NULL; }
    memcpy(fin, out, head);
    memcpy(fin + head, ext, sizeof ext - 1);
    memcpy(fin + head + sizeof ext - 1, out + head, total - head + 1);
    free(out);
    static _Atomic int reported;
    if (atomic_fetch_add(&reported, 1) < 8) LOG("[light-list] %d light loop%s made wave-uniform\n", loops, loops == 1 ? "" : "s");
    return fin;
}

// Keep the guest's SDR output intact and switch entry points using the live HDR uniform.
static char *combine_hdr_lut(const char *sdr, const char *hdr, bool single_lut) {
    const char *main = strstr(sdr, "void main(");
    const char *body = strstr(hdr, "// MONADO_HDR_COMBINED");
    if (!main || !body) return NULL;
    const char *variant = single_lut ? "#define MONADO_HDR_SINGLE_LUT\n" : "";
    const char *tint = single_lut && strstr(sdr, "ltint[2]") ? "#define MONADO_HDR_TITLE_TINT\n" : "";
    char *combined = malloc(strlen(sdr) + strlen(body) + strlen(variant) + strlen(tint) + sizeof "monado_sdr_main\n");
    if (combined)
        sprintf(combined, "%.*svoid monado_sdr_main%s\n%s%s%s",
                (int)(main - sdr), sdr, main + strlen("void main"), variant, tint, body);
    return combined;
}

// Keep the translated guest path available for the draws using the original filter.
static char *bloom_inject_filter(const char *src, const char *filter) {
    const char *array_size = strstr(src, "rscale[129]");
    const char *main = strstr(src, "void main() {");
    if (!main || (array_size && array_size >= main) || !strstr(src, "sampler2D t0;") ||
        !strstr(src, "out vec4 c0;"))
        return NULL;
    static const char scale_block[] =
        "layout(std140, set=1, binding=18) uniform RScale { vec4 rscale[130]; };\n";
    const char *body = main + strlen("void main() {");
    char *patched = malloc(strlen(src) + sizeof scale_block + strlen(filter) + 2);
    if (!patched) return NULL;
    if (array_size) {
        const char *after_size = array_size + strlen("rscale[129]");
        sprintf(patched, "%.*srscale[130]%.*s\n%s%s", (int)(array_size - src), src,
                (int)(body - after_size), after_size, filter, body);
    } else {
        // Unscaled translations omit the renderer's scale block.
        sprintf(patched, "%.*s%svoid main() {\n%s%s", (int)(main - src), src,
                scale_block, filter, body);
    }
    return patched;
}

// Replace each quartet by one normalized filter while keeping the guest's
// per-level weights and nonlinear color processing. Original follows the
// translated texture calls verbatim.
static char *bloom_combine_src(const char *src) {
    char *patched = bloom_inject_filter(src, monado_bloom_combine_setup_glsl);
    if (!patched) return NULL;
    const char *main = strstr(patched, "void main() {");
    const char *first = strstr(main, "texture(t0,");
    // Only replace the sixteen samples belonging to the expected translated program.
    unsigned samples[4] = {0};
    for (const char *p = first; p && *p; p = strstr(p + 1, "texture(t")) {
        if (p[9] >= '0' && p[9] <= '3' && p[10] == ',') samples[p[9] - '0']++;
    }
    for (unsigned i = 0; i < 4; i++) {
        if (samples[i] != 4) { free(patched); return NULL; }
    }
    static const char prefix[] = "(rscale[129].z != 0.0 ? bloom_levels[0] : ";
    size_t capacity = strlen(patched) + sizeof monado_bloom_combine_function_glsl + 16 * sizeof prefix;
    char *result = malloc(capacity);
    if (!result) { free(patched); return NULL; }
    char *out = result;
    out += sprintf(out, "%.*s%s%.*s", (int)(main - patched), patched, monado_bloom_combine_function_glsl,
                   (int)(first - main), main);
    const char *p = first;
    for (const char *sample; (sample = strstr(p, "texture(t")); ) {
        out += sprintf(out, "%.*s", (int)(sample - p), p);
        if (sample[9] < '0' || sample[9] > '3' || sample[10] != ',') {
            *out++ = *sample;
            p = sample + 1;
            continue;
        }
        const char *end = sample + strlen("texture(");
        for (unsigned depth = 1; depth && *end; end++) {
            if (*end == '(') depth++;
            if (*end == ')') depth--;
        }
        out += sprintf(out, "(rscale[129].z != 0.0 ? bloom_levels[%c] : %.*s)",
                       sample[9], (int)(end - sample), sample);
        p = end;
    }
    strcpy(out, p);
    free(patched);
    return result;
}

// Preserve the guest mask, tint, and coverage, then decode its PQ color.
// Encode relative to UI white and undo the later UI gamma so the portrait
// keeps its own HDR grade when blended in the extended-range HUD target.
static char *hdr_layout_color(const char *src, bool portrait, bool capture,
                              bool composite, bool feedback, bool vision_fade, bool save_thumbnail) {
    const char *main = strstr(src, "void main(");
    if (!main) return NULL;
    static const char settings[] =
        "\nlayout(std140,set=1,binding=21) uniform HDRSettings { vec4 hdr; vec4 hdr_grade; vec4 hdr_menu; };\n";
    static const char conversion[] =
        "vec3 menu_pq_to_nits(vec3 c) {\n"
        "  vec3 p=pow(clamp(c,0.0,1.0),vec3(1.0/78.84375));\n"
        "  return 10000.0*pow(max(p-0.8359375,0.0)/(18.8515625-18.6875*p),vec3(1.0/0.1593017578125));\n"
        "}\n"
        "vec3 menu_nits_to_pq(vec3 n) {\n"
        "  vec3 p=pow(clamp(n/10000.0,0.0,1.0),vec3(0.1593017578125));\n"
        "  return pow((0.8359375+18.8515625*p)/(1.0+18.6875*p),vec3(78.84375));\n"
        "}\n"
        "vec3 menu_sdr_to_linear(vec3 c) {\n"
        "  vec3 a=clamp(c,0.0,1.0);\n"
        "  vec3 l=mix(a/12.92,pow((a+0.055)/1.055,vec3(2.4)),greaterThan(a,vec3(0.04045)));\n"
        "  return mat3(0.6274040,0.0690970,0.0163916,0.3292820,0.9195400,0.0880132,0.0433136,0.0113612,0.8955950)*l;\n"
        "}\n";
    static const char capture_samples[] =
        "vec4 menu_sample(sampler2D tex, vec2 uv) {\n"
        "  vec4 c=texture(tex,uv);\n"
        "  if(hdr_menu.x>0.0) c.rgb=menu_pq_to_nits(c.rgb)/100.0;\n"
        "  return c;\n"
        "}\n"
        "#define texture(tex, uv) menu_sample(tex, uv)\n";
    static const char composite_samples[] =
        "vec4 menu_sample(sampler2D tex, vec2 uv, bool live) {\n"
        "  vec4 c=texture(tex,uv);\n"
        "  if(hdr_menu.x==0.0) return c;\n"
        "  float white=max(hdr.x,1.0);\n"
        "#ifdef MONADO_MENU_FEEDBACK\n"
        "  if(!live && hdr_menu.w>0.0) {\n"
        "    vec2 step_uv=vec2(2.0)/vec2(textureSize(t1,0));\n"
        "    vec3 n=menu_pq_to_nits(texture(t1,uv).rgb)*0.5;\n"
        "    n+=menu_pq_to_nits(texture(t1,uv+vec2(step_uv.x,0.0)).rgb)*0.125;\n"
        "    n+=menu_pq_to_nits(texture(t1,uv-vec2(step_uv.x,0.0)).rgb)*0.125;\n"
        "    n+=menu_pq_to_nits(texture(t1,uv+vec2(0.0,step_uv.y)).rgb)*0.125;\n"
        "    n+=menu_pq_to_nits(texture(t1,uv-vec2(0.0,step_uv.y)).rgb)*0.125;\n"
        "    return vec4(n/white,c.a);\n"
        "  }\n"
        "#endif\n"
        "  bool encoded_pq=live && hdr_menu.z>0.0;\n"
        "  bool linear_blur=!live && hdr_menu.y>0.0;\n"
        "  c.rgb=encoded_pq ? menu_pq_to_nits(c.rgb)/white :\n"
        "        linear_blur ? c.rgb*(100.0/white) : menu_sdr_to_linear(c.rgb);\n"
        "  return c;\n"
        "}\n"
        "float menu_saturate(float c) { return hdr_menu.x>0.0 ? max(c,0.0) : saturate(c); }\n"
        "vec2 menu_saturate(vec2 c) { return vec2(menu_saturate(c.x),menu_saturate(c.y)); }\n"
        "#define menu_t0 false\n"
        "#define menu_t1 true\n"
        "#define texture(tex, uv) menu_sample(tex, uv, menu_ ## tex)\n"
        "#define saturate(c) menu_saturate(c)\n";
    static const char finish_composite[] =
        "  if(hdr_menu.x>0.0) {\n"
        "    c0.rgb=menu_nits_to_pq(c0.rgb*max(hdr.x,1.0));\n"
        "    c0.a=clamp(c0.a,0.0,1.0);\n"
        "  }\n";
    static const char finish_portrait[] =
        "  if (hdr_grade.w == 0.0) return;\n"
        "  vec3 p=pow(clamp(c0.rgb,0.0,1.0),vec3(1.0/78.84375));\n"
        "  vec3 n=10000.0*pow(max(p-0.8359375,0.0)/(18.8515625-18.6875*p),vec3(1.0/0.1593017578125));\n"
        "  vec3 l=mat3(1.660491,-0.124550,-0.018151,-0.587641,1.132900,-0.100579,-0.072850,-0.008349,1.118730)*n/max(hdr.z,1.0);\n"
        "  float y=dot(l,vec3(0.2126,0.7152,0.0722));\n"
        "  if(y>0.0 && y<1.0) l*=pow(y,1.0/max(hdr_grade.z,0.01)-1.0);\n"
        "  c0.rgb=sign(l)*mix(1.055*pow(abs(l),vec3(1.0/2.4))-0.055,12.92*abs(l),lessThanEqual(abs(l),vec3(0.0031308)));\n";
    static const char finish_thumbnail[] =
        "  if (hdr_menu.w > 0.0) {\n"
        "    vec3 n = menu_pq_to_nits(c0.rgb);\n"
        "    vec3 l = clamp(mat3(1.660491,-0.124550,-0.018151,-0.587641,1.132900,-0.100579,-0.072850,-0.008349,1.118730)*n/max(hdr.x,1.0),0.0,1.0);\n"
        "    c0.rgb = mix(1.055*pow(l,vec3(1.0/2.4))-0.055,12.92*l,lessThanEqual(l,vec3(0.0031308)));\n"
        "  }\n";
    const char *samples = capture ? capture_samples : composite ? composite_samples : "";
    static const char finish_vision[] =
        "  if (hdr_menu.w > 0.0 && all(lessThanEqual(abs(c0.rgb - vec3(c0.a)), vec3(0.002))))\n"
        "    c0.rgb *= menu_nits_to_pq(vec3(hdr.x));\n";
    const char *finish = save_thumbnail ? finish_thumbnail : composite ? finish_composite : vision_fade ? finish_vision : "";
    const char *portrait_finish = portrait ? finish_portrait : "";
    const char *helpers = capture || composite || vision_fade || save_thumbnail ? conversion : "";
    const char *defines = feedback ? "#define MONADO_MENU_FEEDBACK\n" : "";
    size_t size = strlen(src) + strlen(defines) + strlen(samples) + strlen(finish) + strlen(portrait_finish) +
                  strlen(helpers) + sizeof settings + 128;
    char *out = malloc(size);
    if (out) snprintf(out, size, "%.*s%s%s%s%svoid monado_ui_main%s\nvoid main() {\n"
                      "  monado_ui_main();\n%s%s}\n", (int)(main - src), src,
                      settings, helpers, defines, samples, main + strlen("void main"), finish, portrait_finish);
    return out;
}

static void compile_program(void *arg) {
    Prog *p = arg;
    size_t nv = 0, nf = 0;
    const char *fs_src = p->fi->msl;
    const char *prefilter = bloom_prefilter_src(p->fs_code_hash, p->src[1], p->cmax[1]);
    if (prefilter) fs_src = prefilter;
    const char *tent = bloom_tent_src(p->src[1]);
    if (tent) fs_src = tent;
    { const char *b = gtao_src(p->src[1]); if (b) fs_src = b; }
    char *fs_char = NULL;
    { const char *b = char_light_src(p->src[1], fs_src, &fs_char); if (b) fs_src = b; }
    char *fs_tmaa = NULL;
    { const char *b = tmaa_texel_src(p->src[1], fs_src, &fs_tmaa); if (b) fs_src = b; }
    char *fs_over = NULL;
    char glsl_dir_env[1100];
    const char *glsl_dir = xcde_utf8_getenv("XCDE_GLSL_DIR", glsl_dir_env, sizeof glsl_dir_env) ? glsl_dir_env : NULL;
    if (glsl_dir && *glsl_dir) {  // [XCDE] debugging: a hand-edited fragment shader (<dir>/<code addr>_fs.glsl) replaces the translated one
        fs_over = read_glsl_override(glsl_dir, (unsigned long long)p->code[1], "fs", "fragment");
    }
    char *fs_hdr = NULL;
    bool single_lut = p->fs_code_hash == 0xdd4383c61188347eull;
    if (p->code[1] == 0x72c28b6200ull || single_lut) {
        const char *hdr = fs_over;
#if __has_include("hdr_lut.inc")
        static const char bundled_hdr[] =
#include "hdr_lut.inc"
        ;
        if (!hdr || !strstr(hdr, "// MONADO_HDR_COMBINED")) hdr = bundled_hdr;
#else
        // A build path that skipped tools/build/gen_smaa_inc.py for tools/hdr: HDR output then has no scene grade.
        static _Atomic bool warned;
        if ((!hdr || !strstr(hdr, "// MONADO_HDR_COMBINED")) && !atomic_exchange(&warned, true))
            LOG("[hdr] built without hdr_lut.inc: the HDR scene grade is unavailable (SDR LUT kept)\n");
#endif
        if (hdr) fs_hdr = combine_hdr_lut(fs_src, hdr, single_lut);
        // The LUT override must provide the original SDR entry point for a live switch.
        free(fs_over);
        fs_over = NULL;
    }
    const char *vs_src = p->vi->msl;
    char *vs_over = NULL;
    if (glsl_dir && *glsl_dir) {  // [XCDE] the same for vertex shaders (<dir>/<code addr>_vs.glsl)
        vs_over = read_glsl_override(glsl_dir, (unsigned long long)p->code[0], "vs", "vertex");
        if (vs_over) vs_src = vs_over;
    }
    p->point_writer = !vs_over && p->no_fs && !p->gi && !p->vkey.xfb_n &&
                      p->vi->uses_gmem_store && p->vi->cbuf_size[0] >= 0x118
        ? point_writer_program(p, &p->writer_hash) : WRITER_UNKNOWN;
    p->cpu_writer = p->point_writer != WRITER_UNKNOWN ? cw_program(p->writer_hash, p->code[0]) : NULL;
    p->gpu_cull_transform_attr = gpu_draw_cull && !vs_over && !fs_over ? rigid_cull_program(p, &p->gpu_cull_cb3_row) : 0;
    p->material_source = gpu_draw_materials && !p->gi && !p->no_fs &&
        vs_src == p->vi->msl && fs_src == p->fi->msl;
    p->vertex_translated = vs_src == p->vi->msl;
    p->fragment_translated = fs_src == p->fi->msl;
    // These shader pairs forward clip XYW (v5, v3 and v6 respectively) and only
    // read the feedback textures at the resulting projected screen position.
    if (p->vertex_translated && p->fragment_translated && !p->gi &&
        (p->fi->ntex == 9 || p->fi->ntex == 4 || p->fi->ntex == 7 || p->fi->ntex == 10 || p->fi->ntex == 13)) {
        uint64_t fragment = glsl_projected_hash(fs_src);
        if (fragment == 0x10b95fe839df0f23ull &&
            glsl_projected_hash(vs_src) == 0x4e5602b7efd4b5d2ull)
            p->projected_feedback = FEEDBACK_PROJECTED_MATERIAL;
        else if (fragment == 0x82f85c4b0e7fe5c9ull &&
                 glsl_projected_hash(vs_src) == 0x08810d5af51ed506ull)
            p->projected_feedback = FEEDBACK_PROJECTED_SURFACE;
        else if (fragment == 0x7bc497db9c9c3d79ull &&
                 glsl_projected_hash(vs_src) == 0xa3cd03d38a728e6bull)
            p->projected_feedback = FEEDBACK_PROJECTED_DETAIL;
        // (Banquet Hall character material, vs 72d95b7400 / fs 72d95b7b00: v7 = gl_Position; t5/t7/t8/t9 read at
        // v7.xy / v7.w * (0.5, -0.5) + 0.5 - the pixel itself)
        else if (fragment == 0xaa60078e9f0440d1ull &&
                 glsl_projected_hash(vs_src) == 0x3ca5bfaeac5a886bull)
            p->projected_feedback = FEEDBACK_PROJECTED_BOUNDS_ONLY;
        // (the same with vs 72d95b9c00 / fs 72d95ba300: v8 = gl_Position; t9..t12 read at v8.xy / v8.w * (0.5, -0.5) + 0.5)
        else if (fragment == 0x5e768a8c3bd7d52eull &&
                 glsl_projected_hash(vs_src) == 0xe775ef3e56dfaeccull)
            p->projected_feedback = FEEDBACK_PROJECTED_BOUNDS_ONLY2;
    }
    if (p->vertex_translated && p->fragment_translated && !p->gi && !p->no_fs) {
        p->own_pixel_feedback_mask = shader_own_pixel_mask_from_info(p->fi->tex_uv_source, p->fi->ntex, p->vi->clip_v_mask);
        static int meta_log = -1;
        if (meta_log < 0) { const char *e = getenv("XCDE_SHADER_META"); meta_log = e && atoi(e) != 0; }
        if (meta_log && (p->own_pixel_feedback_mask || p->gpu_cull_transform_attr || p->vi->clip_v_mask)) {
            LOG("[shader-meta] vs %llx fs %llx (hash %016llx): clip_v=%#x own_px=%#llx sampled=%#llx ntex=%d rigid_attr=%u cb3_row=%u\n",
                (unsigned long long)p->code[0], (unsigned long long)p->code[1], (unsigned long long)p->fs_code_hash,
                p->vi->clip_v_mask, (unsigned long long)p->own_pixel_feedback_mask,
                (unsigned long long)p->fi->sampled_tex_mask, p->fi->ntex,
                (unsigned)p->gpu_cull_transform_attr, (unsigned)p->gpu_cull_cb3_row);
        }
    }
    if (p->gpu_cull_transform_attr) {
        static _Atomic bool logged;
        if (!atomic_exchange(&logged, true)) LOG("[gpu-draw] recognized the rigid instanced vertex shader\n");
    }
    char *fs_ll = fs_over || p->no_fs ? NULL : light_list_src(fs_src);  // [XCDE] T-LIGHT-LIST (after the hashes above)
    if (fs_ll) fs_src = fs_ll;
    unsigned miss0 = vk_spirv_tl_misses;
    uint32_t *sv = vk_glsl_to_spirv(vs_src, STAGE_VERTEX, "vs", &nv);
    uint64_t fs_hash = p->src[1] && p->cmax[1] >= 0x230 ?
        hmix(1469598103934665603ull, (const void *)(uintptr_t)(p->src[1] + 0x30), 0x200) : 0;
    p->bloom_pyramid = p->fs_code_hash == 0xa7ffb4f517ca37f8ull || fs_hash == 0x8d49cdaa5b92418aull;
    const char *downsample = getenv("XCDE_BLOOM_DOWNSAMPLE");
    bool patch_reduction = p->bloom_pyramid && (!downsample || atoi(downsample) != 0);
    bool patch_radius = !tent && p->fs_code_hash == 0x8362c9b8f36eb2b0ull;
    const char *filter = patch_reduction ? monado_bloom_downsample_glsl
                                        : patch_radius ? monado_bloom_guest_radius_glsl : NULL;
    bool patch_combine = p->fs_code_hash == 0x003121d00214bcf8ull;
    char *fs_bloom = NULL;
    if (!fs_hdr && !fs_over) {
        if (patch_combine) fs_bloom = bloom_combine_src(fs_src);
        else if (filter) fs_bloom = bloom_inject_filter(fs_src, filter);
    }
    bool portrait = p->fs_code_hash == 0x22d2d0ca8e135fe4ull ||
                    p->fs_code_hash == 0xb46dac89bce794eaull;
    bool menu_capture = p->fs_code_hash == 0x092e2f5ea49d8de9ull;
    bool menu_composite = p->fs_code_hash == 0xb46dac89bce794eaull ||
                          p->fs_code_hash == 0x6800de7120f4d600ull;
    bool vision_fade = p->fs_code_hash == 0xa7e0523761a10e91ull;
    bool save_thumbnail = p->fs_code_hash == 0x67f9fe4b5f734db1ull;
    char *fs_layout = !fs_over && (portrait || menu_capture || menu_composite || vision_fade || save_thumbnail)
                      ? hdr_layout_color(fs_src, portrait, menu_capture, menu_composite,
                                         p->fs_code_hash == 0x6800de7120f4d600ull, vision_fade, save_thumbnail) : NULL;
    const char *fragment = fs_hdr ? fs_hdr : fs_over ? fs_over :
                           fs_bloom ? fs_bloom : fs_layout ? fs_layout : fs_src;
    uint32_t *sf = sv ? vk_glsl_to_spirv(fragment, STAGE_FRAGMENT, "fs", &nf) : NULL;
    bool hdr_lut = fs_hdr && sf;
    p->hdr_menu_blur = fs_layout && sf && (menu_capture || menu_composite);
    if (sv && (fs_hdr || fs_layout) && !sf)
        sf = vk_glsl_to_spirv(fs_src, STAGE_FRAGMENT, "fs", &nf);
    p->bloom_prefilter = prefilter && !fs_hdr && !fs_over && sf;
    p->bloom_tent = !fs_over && sf && (tent || ((patch_radius || patch_combine) && fs_bloom));
    // The alternate seed samples a scene buffer already reduced to half resolution.
    p->bloom_seed = p->bloom_prefilter || p->fs_code_hash == 0x1658aa1a7e3e6a20ull;
    p->bloom_combine = patch_combine && fs_bloom && sf;
    p->bloom_downsample = patch_reduction && fs_bloom && sf;
    if (sv && fs_bloom && !sf)
        sf = vk_glsl_to_spirv(fs_src, STAGE_FRAGMENT, "fs", &nf);
    free(fs_bloom);
    free(fs_hdr);
    free(fs_layout);
    free(fs_over); free(vs_over); free(fs_char); free(fs_tmaa); free(fs_ll);
    if (!sv || !sf) { free(sv); free(sf); atomic_store(&p->state, 2); return; }
    p->nbinds = vk_reflect(sv, nv, p->binds, MAX_BIND);
    p->nbinds += vk_reflect(sf, nf, p->binds + p->nbinds, MAX_BIND - p->nbinds);
    if (p->gi) {  // [XCDE] geometry stage
        size_t ng = 0;
        uint32_t *sg = vk_glsl_to_spirv(p->gi->msl, STAGE_GEOMETRY, "gs", &ng);
        if (!sg) { free(sv); free(sf); atomic_store(&p->state, 2); return; }
        p->nbinds += vk_reflect(sg, ng, p->binds + p->nbinds, MAX_BIND - p->nbinds);
        p->gs = vk_module(sg, ng);
        free(sg);
    }
    p->vs = vk_module(sv, nv);
    p->fs = vk_module(sf, nf);
    free(sv);
    free(sf);
    p->hdr_lut = hdr_lut && p->fs;
    if (p->hdr_lut) atomic_store(&hdr_lut_override_loaded, true);
    p->layout = make_layout(p, p->gi ? 3 : 2, VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT);
    p->spv_new = (uint8_t)(vk_spirv_tl_misses - miss0);
    p->t_c1 = SDL_GetTicksNS();
    if (p->spv_new && !getenv("XCDE_PRECOMPILING")) {  // [XCDE] T211: a variant the precompilation didn't make - how it
        static int nl;                                // differs from its guess (float inputs / targets / textures)
        if (nl++ < 400) {
            uint32_t ai = 0, au = 0, rt = 0;
            for (int i = 0; i < 32; i++) { if (p->vkey.attr_kind[i] == 1) ai |= 1u << i; if (p->vkey.attr_kind[i] == 2) au |= 1u << i; }
            for (int i = 0; i < 8; i++) if (p->fkey.rt_kind[i]) rt |= (uint32_t)p->fkey.rt_kind[i] << (i * 2);
            LOG("[variant-miss] vs %llx fs %llx | in int %x uint %x | rt %x | tex_uint %x | xfb %d gs %d atest %d dm1 %d flip %d%d | no_fs %d | %d new\n",
                (unsigned long long)p->code[0], (unsigned long long)p->code[1], ai, au, rt, p->fkey.tex_uint, p->vkey.xfb_n,
                p->gi != NULL, p->fkey.alpha_func, p->vkey.depth_minus_one, p->vkey.flip_x, p->vkey.flip_y, p->no_fs, p->spv_new);
        }
    }
    atomic_fetch_add(&stat_compiles, 1);
    atomic_store(&p->state, p->vs && p->fs && (!p->gi || p->gs) ? 1 : 2);
}

static void translate_program(void *arg) {
    Prog *p = arg;
    maxwell_gmem_base = HEAP_BASE;
    maxwell_gmem_size = HEAP_MAX;
    maxwell_vertex_address32 = g_vk.driver_props.driverID == VK_DRIVER_ID_MESA_RADV &&
                               g_vk.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
    p->t_x0 = SDL_GetTicksNS();
    xlat_lock();
    p->t_xl = SDL_GetTicksNS();
    // [XCDE] XCDE_TRACE_TRANSLATE=1: start / end of every translation (finds a translation that never ends).
    static _Thread_local int trace_tr = -1;  // [XCDE] T281: precompile workers bypass xlat_lock
    if (trace_tr < 0) trace_tr = getenv("XCDE_TRACE_TRANSLATE") != NULL;
    if (trace_tr) LOG("[xlat] begin vs=%llx fs=%llx""%c", (unsigned long long)p->code[0], (unsigned long long)p->code[1], 10);
    p->vi = maxwell_translate((const uint8_t *)(uintptr_t)p->src[0], p->cmax[0], STAGE_VERTEX, &p->vkey);
    if (p->vi->msl && p->gcode) {  // [XCDE] geometry stage: fed by the vertex outputs, feeds the fragment inputs
        p->gkey.vs_out_mask = p->vi->out_mask;
        p->gi = maxwell_translate((const uint8_t *)(uintptr_t)p->gsrc, p->gcmax, STAGE_GEOMETRY, &p->gkey);
        if (!p->gi->msl) LOG("[shader] GS translate failed: %s (code %llx)\n", p->gi->error, (unsigned long long)p->gcode);
    }
    if (p->vi->msl && (!p->gcode || p->gi->msl) && p->no_fs) {  // [XCDE] depth-only: an empty fragment shader
        p->fi = calloc(1, sizeof *p->fi);
        p->fi->stage = STAGE_FRAGMENT;
        p->fi->msl = strdup("#version 460\nvoid main() {}\n");
    } else if (p->vi->msl && (!p->gcode || p->gi->msl)) {
        p->fkey.vs_out_mask = p->gi ? p->gi->out_mask : p->vi->out_mask;
        p->fi = maxwell_translate((const uint8_t *)(uintptr_t)p->src[1], p->cmax[1], STAGE_FRAGMENT, &p->fkey);
    }
    if (trace_tr) LOG("[xlat] end   vs=%llx fs=%llx""%c", (unsigned long long)p->code[0], (unsigned long long)p->code[1], 10);
    xlat_unlock();
    p->t_x1 = SDL_GetTicksNS();
    if (!p->vi->msl) {
        LOG("[shader] VS translate failed: %s (code %llx)\n", p->vi->error, (unsigned long long)p->code[0]);
        atomic_store(&p->state, 2);
        return;
    }
    if (!p->fi || !p->fi->msl) {
        if (p->fi) LOG("[shader] FS translate failed: %s\n", p->fi->error);
        atomic_store(&p->state, 2);
        return;
    }
    p->vs_uses_vid = strstr(p->vi->msl, "gl_VertexIndex") != NULL;
    {
        ShaderInfo *sis[3] = {p->vi, p->fi, p->gi};
        for (int s = 0; s < 3; s++)
            for (int i = 0; sis[s] && i < sis[s]->ntex; i++) {
                if (sis[s]->tex[i].is_image) {
                    p->has_images = true;
                    if (sis[s]->tex[i].image_store || sis[s]->tex[i].image_atomic) p->has_image_writes = true;
                }
                if (s == 1 && sis[s]->tex[i].scaled_gather) p->has_scaled_gather = true;
            }
    }
    save_glsl(p->vi->msl, p->code[0], "vs");
    save_glsl(p->fi->msl, p->code[1], "fs");
    {   // [FIX-TEX] XCDE_DUMP_FS_HASH=<hash>: writes the translated GLSL of the fragment shader with that hash (and the vertex shader
        // of the same program) to build/glsl/<hash>_fs.glsl / _vs.glsl. The hash is the one the [hunt] log lines / skip_fs.txt show.
        const char *dh = getenv("XCDE_DUMP_FS_HASH");
        if (dh && *dh && p->code[1]) {
            uint64_t want = strtoull(dh, NULL, 16), got = hmix(1469598103934665603ull, (const void *)(uintptr_t)(p->code[1] + 0x30), 0x200);
            if (want && got == want) {
                mkdir("build/glsl", 0755);
                const char *srcs[2] = {p->fi->msl, p->vi->msl}, *suf[2] = {"fs", "vs"};
                for (int k = 0; k < 2; k++) {
                    char path[256];
                    snprintf(path, sizeof path, "build/glsl/%016llx_%s.glsl", (unsigned long long)got, suf[k]);
                    FILE *f = fopen(path, "w");
                    if (f) { fputs(srcs[k], f); fclose(f); }
                }
                LOG("[tex-fix] dumped GLSL of fragment shader %016llx (vs %llx fs %llx) to build/glsl/%c", (unsigned long long)got,
                    (unsigned long long)p->code[0], (unsigned long long)p->code[1], 10);
            }
        }
    }
    if (p->gi) save_glsl(p->gi->msl, p->gcode, "gs");
    run_job_ex(compile_program, p, !p->prewarmed);
}

// [XCDE] T185: program and pipeline tables (render thread only) grow. Fixed at 4096 / 8192 entries with a probe loop that
// never ended once a table was full, the render thread spun forever after ~69 min of real-time play (soak run
// 2026-10-20: frame 89,121, render thread in get_program, no frame for the remaining 52 min). Entries are never removed
// (streamed shaders reuse guest addresses with new contents: new keys), so the tables must hold the whole session.
typedef struct { uint64_t key; void *val; } HEnt;
typedef struct { HEnt *e; uint32_t cap, n; const char *name; } HTab;
static HEnt *htab_slot(HTab *t, uint64_t h) {  // the entry of key h, or the empty one it would take (h != 0)
    if (!t->cap || (t->n + 1) * 2 > t->cap) {  // (grow at half full: short probes, and an empty slot always exists)
        HTab o = *t;
        t->cap = o.cap ? o.cap * 2 : 4096;
        t->e = calloc(t->cap, sizeof *t->e);
        t->n = 0;
        for (uint32_t i = 0; i < o.cap; i++) if (o.e[i].key) { *htab_slot(t, o.e[i].key) = o.e[i]; t->n++; }
        free(o.e);
        if (o.cap) LOG("[vk] %s table: %u entries, grown to %u%c", t->name, t->n, t->cap, 10);
    }
    uint32_t i = (uint32_t)(h ^ (h >> 31)) & (t->cap - 1);
    while (t->e[i].key && t->e[i].key != h) i = (i + 1) & (t->cap - 1);
    return &t->e[i];
}
static HTab prog_tab = {.name = "program"};

// [XCDE] Texture units of `stage` whose bound texture is a depth-stencil image read in STENCIL mode (NVN depth-stencil mode
// of the view if it sets one, else of the texture): the shader samples those as unsigned integers (ShaderKey.tex_uint).
// NVN: 0 depth, 1 stencil (seen in the game: the stencil-reading shader samples a mode-1 D24S8).
// [XCDE] Perf: precomputed per-NVN-format flags (bit 0: uint sampler, bit 1: has stencil, bit 2: is depth)
// to avoid cross-TU vk_format / renderer_format_has_stencil / renderer_format_is_depth calls on the draw hot path.
static uint8_t s_nvn_fmt_flags[256];
static void nvn_fmt_flags_init(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint8_t fl = 0;
        switch (vk_format(i)) {
        case VK_FORMAT_R8_UINT: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R16_UINT:
        case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R32_UINT: case VK_FORMAT_R32G32_UINT:
        case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_A2B10G10R10_UINT_PACK32:
            fl |= 1u; break;
        default: break;
        }
        if (renderer_format_has_stencil(i)) fl |= 2u;
        if (renderer_format_is_depth(i)) fl |= 4u;
        s_nvn_fmt_flags[i] = fl;
    }
}
__attribute__((noinline, cold)) static uint8_t nvn_fmt_flags_slow(uint32_t f) {
    uint8_t fl = 0;
    switch (vk_format(f)) {
    case VK_FORMAT_R8_UINT: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R16_UINT:
    case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R32_UINT: case VK_FORMAT_R32G32_UINT:
    case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_A2B10G10R10_UINT_PACK32:
        fl |= 1u; break;
    default: break;
    }
    if (renderer_format_has_stencil(f)) fl |= 2u;
    if (renderer_format_is_depth(f)) fl |= 4u;
    return fl;
}
static inline __attribute__((always_inline)) uint8_t nvn_fmt_flags(uint32_t f) {
    if (__builtin_expect(f < 256u, 1)) return s_nvn_fmt_flags[f];
    return nvn_fmt_flags_slow(f);
}

static bool tex_entry_uint(NvnTexEntry *e) {
    if (__builtin_expect(e->tex_uint_state != 0, 1)) return e->tex_uint_state == 2;
    if (!e->tex) return false;
    uint32_t f = e->has_view && (e->view.setmask & 4) ? e->view.format : e->tex->format;
    uint32_t mode = e->has_view && (e->view.setmask & 16) ? e->view.ds_mode : e->tex->ds_mode;
    bool u = (nvn_fmt_flags(f) & 1u) || ((nvn_fmt_flags(e->tex->format) & 2u) && mode == 1);
    e->tex_uint_state = u ? 2 : 1;
    return u;
}

static _Atomic bool g_tex_uint_stale;

static uint32_t stencil_unit_mask(int stage) {
    if (!st.tpool) return 0;
    if (stage >= 0 && stage < 6 && !st.tex_uint_dirty[stage]) return st.tex_uint_mask[stage];
    static int trace_ds = -1;
    if (trace_ds < 0) trace_ds = getenv("XCDE_TRACE_DS") != NULL;
    uint32_t mask = 0;
    uint32_t bound = (stage >= 0 && stage < 6) ? st.tex_bound_mask[stage] : 0xffffffffu;
    NvnTexEntry *entries = (NvnTexEntry *)st.tpool->entries;
    uint32_t tcount = (uint32_t)st.tpool->count;
    while (bound) {
        int u = __builtin_ctz(bound);
        bound &= bound - 1u;
        uint64_t h = st.tex[stage][u];
        uint32_t tic = h & 0xFFFFF;
        if (!h || tic >= tcount) continue;
        NvnTexEntry *e = &entries[tic];
        if (!e->tex) continue;
        if (trace_ds && (nvn_fmt_flags(e->tex->format) & 2u)) {
            static uint32_t seen[8]; static int n;
            uint32_t mode = e->has_view && (e->view.setmask & 16) ? e->view.ds_mode : e->tex->ds_mode;
            uint32_t sig = e->tex->format << 8 | mode;
            bool dup = false;
            for (int i = 0; i < n; i++) dup |= seen[i] == sig;
            if (!dup && n < 8) { seen[n++] = sig; LOG("[ds] stage %d unit %d fmt %#x view %d mode %u (texture %u)\n", stage, u, e->tex->format, e->has_view ? (int)e->view.ds_mode : -1, mode, e->tex->ds_mode); }
        }
        if (tex_entry_uint(e)) mask |= 1u << u;
    }
    if (stage >= 0 && stage < 6) {
        st.tex_uint_mask[stage] = mask;
        st.tex_uint_dirty[stage] = 0;
    }
    return mask;
}

static uint8_t g_draw_gs_in = 1;  // [XCDE] input primitive class of the draw being set up (geometry shaders): 1 points, 2 lines, 3 triangles
static uint32_t prog_tab_gen, pipe_tab_gen;  // (bumped when prog_tab / pipe_tab is cleared)
static bool g_prewarming;      // [XCDE] (build-wait log) prewarm_drain is asking for programs / pipelines
static Prog *get_program_(NvnProgram *np, const ShaderKey *vkey, const ShaderKey *fkey, bool lookup_only);

// [XCDE] T191: NVN alpha test as a fragment shader variant. XCDE_ALPHA_TEST=0: ignored (the old behaviour).
static bool alpha_test_on(void) {
    static int on = -1;
    if (on < 0) on = !getenv("XCDE_ALPHA_TEST") || atoi(getenv("XCDE_ALPHA_TEST")) != 0;
    return on;
}
// float -> half-float bits, round to nearest even (the alpha reference in the shader key)
static uint16_t f32_to_f16(float f) {
    uint32_t x; memcpy(&x, &f, 4);
    uint32_t sign = (x >> 16) & 0x8000u, e = (x >> 23) & 0xFF, m = x & 0x7FFFFFu;
    if (e == 0xFF) return (uint16_t)(sign | 0x7C00u | (m ? 0x200u : 0));
    int he = (int)e - 127 + 15;
    if (he >= 31) return (uint16_t)(sign | 0x7C00u);
    if (he <= 0) {  // subnormal half (or zero)
        if (he < -10) return (uint16_t)sign;
        m |= 0x800000u;
        uint32_t shift = (uint32_t)(14 - he), v = m >> shift, rem = m & ((1u << shift) - 1), half = 1u << (shift - 1);
        if (rem > half || (rem == half && (v & 1))) v++;
        return (uint16_t)(sign | v);
    }
    uint32_t v = ((uint32_t)he << 10) | (m >> 13), rem = m & 0x1FFFu;
    if (rem > 0x1000u || (rem == 0x1000u && (v & 1))) v++;  // (a carry into the exponent is still correct)
    return (uint16_t)(sign | v);
}
// [XCDE] perf: ~81 % of draws use the previous draw's program with the same keys: the byte-wise key hash is skipped then
static Prog *get_program(NvnProgram *np, ShaderKey *vkey, ShaderKey *fkey) {
    static NvnProgram *l_np;
    static ShaderKey l_v, l_f;
    static uint64_t l_code[3], l_hash[3];
    static uint8_t l_gs_in, l_mask;
    static uint32_t l_gen = ~0u;
    static Prog *l_p;
    if (l_p && np == l_np && l_gen == prog_tab_gen && l_gs_in == g_draw_gs_in && l_mask == np->stage_mask &&
        l_code[0] == np->stages[0].code_addr && l_code[1] == np->stages[1].code_addr && l_code[2] == np->stages[2].code_addr &&
        l_hash[0] == np->stages[0].code_hash && l_hash[1] == np->stages[1].code_hash && l_hash[2] == np->stages[2].code_hash &&
        !memcmp(vkey, &l_v, sizeof l_v) && !memcmp(fkey, &l_f, sizeof l_f))
        return l_p;
    Prog *p = get_program_(np, vkey, fkey, false);
    l_np = np; l_v = *vkey; l_f = *fkey; l_gs_in = g_draw_gs_in; l_mask = np->stage_mask; l_gen = prog_tab_gen; l_p = p;
    for (int i = 0; i < 3; i++) { l_code[i] = np->stages[i].code_addr; l_hash[i] = np->stages[i].code_hash; }
    return p;
}
static uint64_t hash_words(uint64_t h, const void *p, size_t n);
static Prog *get_program_(NvnProgram *np, const ShaderKey *vkey, const ShaderKey *fkey, bool lookup_only) {
    if (!(np->stage_mask & 1)) return NULL;  // [XCDE] a program without a fragment stage gets an empty one (no_fs)
    // [XCDE] #102: a vertex stage without code (the live object read while set_shaders refills it) went to the translator
    // as a NULL blob: an access violation at 0x88. No program for that draw, as without a vertex stage.
    if (!np->stages[0].code_addr || !nvn_stage_code(&np->stages[0])) return NULL;
    // [XCDE] T185: keyed by content only (T125 hashes), not by guest address - the same shaders streamed in again at
    // another address made new programs and pipelines (~10,000 program builds in 69 min of soak play, private memory
    // +0.8 GB/h). Translation reads only the code and the key, so equal content gives the same program.
    uint64_t h = 0xcbf29ce484222325ull;
    h = (h ^ ((uint64_t)(np->stages[0].code_addr != 0) | ((uint64_t)(np->stages[1].code_addr != 0) << 1))) * 0x9E3779B97F4A7C15ull;
    h = (h ^ np->stages[0].code_hash) * 0x9E3779B97F4A7C15ull;
    h = (h ^ np->stages[1].code_hash) * 0x9E3779B97F4A7C15ull;
    h = (h ^ np->stages[2].code_hash) * 0x9E3779B97F4A7C15ull;
    h = hash_words(h, vkey, sizeof *vkey);
    uint64_t rt8;
    memcpy(&rt8, fkey->rt_kind, 8);
    h = (h ^ rt8) * 0x9E3779B97F4A7C15ull;
    h = (h ^ (uint64_t)fkey->tex_uint) * 0x9E3779B97F4A7C15ull;
    if (fkey->alpha_func) { h = (h ^ (fkey->alpha_func | (uint64_t)fkey->alpha_ref << 8)) * 0x9E3779B97F4A7C15ull; }
    ShaderKey gkey = {0}, vk2 = *vkey;  // [XCDE] geometry stage: it applies the clip-space epilogue (flip, depth remap), not the VS
    bool has_gs = (np->stage_mask & 4) && np->stages[2].code_addr;
    if (has_gs) {
        gkey.glsl = 1; gkey.flip_y = vkey->flip_y; gkey.flip_x = vkey->flip_x; gkey.depth_minus_one = vkey->depth_minus_one;
        gkey.wide_ui = vkey->wide_ui;  // [XCDE] #97
        gkey.gs_in = g_draw_gs_in; gkey.tex_uint = stencil_unit_mask(2);
        vk2.flip_y = vk2.flip_x = false; vk2.depth_minus_one = false; vk2.wide_ui = 0;
        h = (h ^ ((uint64_t)gkey.gs_in | ((uint64_t)gkey.tex_uint << 8))) * 0x9E3779B97F4A7C15ull;
    }
    h ^= h >> 32;
    if (!h) h = 1;
    HEnt *slot = htab_slot(&prog_tab, h);
    if (slot->key) return slot->val;
    if (lookup_only) return NULL;
    Prog *p = calloc(1, sizeof *p);
    slot->key = h;
    slot->val = p;
    prog_tab.n++;
    p->cliff_candidate = cliff_program_known(np);
    p->fs_code_hash = np->stages[1].code_hash;
    for (int i = 0; i < 2; i++) {
        p->code[i] = np->stages[i].code_addr;
        p->src[i] = nvn_stage_code(&np->stages[i]);
        p->cmax[i] = np->stages[i].const_offset ? np->stages[i].const_offset : 0x10000;
    }
    p->vkey = has_gs ? vk2 : *vkey;
    p->fkey = *fkey;
    p->no_fs = !(np->stage_mask & 2) || !np->stages[1].code_addr;
    if (has_gs) {
        p->gkey = gkey;
        p->gcode = np->stages[2].code_addr;
        p->gsrc = nvn_stage_code(&np->stages[2]);
        p->gcmax = np->stages[2].const_offset ? np->stages[2].const_offset : 0x10000;
    }
    p->t_new = SDL_GetTicksNS();
    p->prewarmed = g_prewarming;
    run_translate(translate_program, p);
    return p;
}

// ================================================================== vertex formats / fixed function tables
static int attr_kind(uint32_t fmt) {
    switch (fmt) {
    case 0x03: case 0x08: case 0x0B: case 0x0F: case 0x14: case 0x17: case 0x1B: case 0x20: case 0x23:
    case 0x27: case 0x2C: case 0x2F: case 0x3E:
        return 2;
    case 0x04: case 0x09: case 0x0C: case 0x10: case 0x15: case 0x18: case 0x1C: case 0x21: case 0x24:
    case 0x28: case 0x2D: case 0x30:
        return 1;
    default: return 0;
    }
}

static VkFormat vertex_format(uint32_t f) {
    switch (f) {
    case 0x01: return VK_FORMAT_R8_UNORM;
    case 0x02: return VK_FORMAT_R8_SNORM;
    case 0x03: return VK_FORMAT_R8_UINT;
    case 0x04: return VK_FORMAT_R8_SINT;
    case 0x05: return VK_FORMAT_R16_SFLOAT;
    case 0x06: return VK_FORMAT_R16_UNORM;
    case 0x07: return VK_FORMAT_R16_SNORM;
    case 0x08: return VK_FORMAT_R16_UINT;
    case 0x09: return VK_FORMAT_R16_SINT;
    case 0x0A: return VK_FORMAT_R32_SFLOAT;
    case 0x0B: return VK_FORMAT_R32_UINT;
    case 0x0C: return VK_FORMAT_R32_SINT;
    case 0x0D: return VK_FORMAT_R8G8_UNORM;
    case 0x0E: return VK_FORMAT_R8G8_SNORM;
    case 0x0F: return VK_FORMAT_R8G8_UINT;
    case 0x10: return VK_FORMAT_R8G8_SINT;
    case 0x11: return VK_FORMAT_R16G16_SFLOAT;
    case 0x12: return VK_FORMAT_R16G16_UNORM;
    case 0x13: return VK_FORMAT_R16G16_SNORM;
    case 0x14: return VK_FORMAT_R16G16_UINT;
    case 0x15: return VK_FORMAT_R16G16_SINT;
    case 0x16: return VK_FORMAT_R32G32_SFLOAT;
    case 0x17: return VK_FORMAT_R32G32_UINT;
    case 0x18: return VK_FORMAT_R32G32_SINT;
    case 0x19: return VK_FORMAT_R8G8B8_UNORM;
    case 0x1A: return VK_FORMAT_R8G8B8_SNORM;
    case 0x1B: return VK_FORMAT_R8G8B8_UINT;
    case 0x1C: return VK_FORMAT_R8G8B8_SINT;
    case 0x1D: return VK_FORMAT_R16G16B16_SFLOAT;
    case 0x1E: return VK_FORMAT_R16G16B16_UNORM;
    case 0x1F: return VK_FORMAT_R16G16B16_SNORM;
    case 0x20: return VK_FORMAT_R16G16B16_UINT;
    case 0x21: return VK_FORMAT_R16G16B16_SINT;
    case 0x22: return VK_FORMAT_R32G32B32_SFLOAT;
    case 0x23: return VK_FORMAT_R32G32B32_UINT;
    case 0x24: return VK_FORMAT_R32G32B32_SINT;
    case 0x25: return VK_FORMAT_R8G8B8A8_UNORM;
    case 0x26: return VK_FORMAT_R8G8B8A8_SNORM;
    case 0x27: return VK_FORMAT_R8G8B8A8_UINT;
    case 0x28: return VK_FORMAT_R8G8B8A8_SINT;
    case 0x29: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case 0x2A: return VK_FORMAT_R16G16B16A16_UNORM;
    case 0x2B: return VK_FORMAT_R16G16B16A16_SNORM;
    case 0x2C: return VK_FORMAT_R16G16B16A16_UINT;
    case 0x2D: return VK_FORMAT_R16G16B16A16_SINT;
    case 0x2E: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case 0x2F: return VK_FORMAT_R32G32B32A32_UINT;
    case 0x30: return VK_FORMAT_R32G32B32A32_SINT;
    case 0x3D: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case 0x69: return VK_FORMAT_A2B10G10R10_SNORM_PACK32;
    case 0x3F: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case 0x40: return VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;
    case 0x51: return VK_FORMAT_R8_UINT;
    default: {  // [FIX-TEX] unknown NVN vertex format: read as 4 floats (garbage colours); say so once per format
        static uint8_t seen_f[256];
        if (f < 256 && !seen_f[f]++) LOG("[tex-fix] unknown NVN vertex format %#x: read as R32G32B32A32_SFLOAT%c", f, 10);
        return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
    }
}

// 3-component 8/16-bit vertex formats aren't universally supported: read 4 components instead.
static VkFormat vertex_format_supported(VkFormat f) {
    static uint8_t known[256];  // 1 ok, 2 not
    uint32_t i = f < 256 ? f : 0;
    if (!known[i]) {
        VkFormatProperties p;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, f, &p);
        known[i] = (p.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) ? 1 : 2;
        // [XCDE] spec_lowend_gpu N2: XCDE_VFMT_SIM=amd treats the 3-component 8 / 16-bit formats AMD's drivers lack as
        // unsupported, to test the fallback on another GPU
        static int sim = -1;
        if (sim < 0) sim = getenv("XCDE_VFMT_SIM") && !strcmp(getenv("XCDE_VFMT_SIM"), "amd");
        if (sim && ((f >= VK_FORMAT_R8G8B8_UNORM && f <= VK_FORMAT_R8G8B8_SRGB) || (f >= VK_FORMAT_R16G16B16_UNORM && f <= VK_FORMAT_R16G16B16_SFLOAT)))
            known[i] = 2;
        LOG("[vk] vertex format %d in use%s\n", f, known[i] == 1 ? "" : " (not supported)");
    }
    if (known[i] == 1) return f;
    { static uint8_t told[256]; if (!told[i]++) LOG("[vk] vertex format %d unsupported: read as 4 components\n", f); }
    switch (f) {
    case VK_FORMAT_R8G8B8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_R8G8B8_SNORM: return VK_FORMAT_R8G8B8A8_SNORM;
    case VK_FORMAT_R8G8B8_UINT: return VK_FORMAT_R8G8B8A8_UINT;
    case VK_FORMAT_R8G8B8_SINT: return VK_FORMAT_R8G8B8A8_SINT;
    case VK_FORMAT_R16G16B16_SFLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case VK_FORMAT_R16G16B16_UNORM: return VK_FORMAT_R16G16B16A16_UNORM;
    case VK_FORMAT_R16G16B16_SNORM: return VK_FORMAT_R16G16B16A16_SNORM;
    case VK_FORMAT_R16G16B16_UINT: return VK_FORMAT_R16G16B16A16_UINT;
    case VK_FORMAT_R16G16B16_SINT: return VK_FORMAT_R16G16B16A16_SINT;
    default: return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
}

static VkBlendFactor blend_factor(uint8_t f) {
    switch (f) {
    case 1: return VK_BLEND_FACTOR_ZERO;
    case 2: return VK_BLEND_FACTOR_ONE;
    case 3: return VK_BLEND_FACTOR_SRC_COLOR;
    case 4: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 5: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 6: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 7: return VK_BLEND_FACTOR_DST_ALPHA;
    case 8: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 9: return VK_BLEND_FACTOR_DST_COLOR;
    case 10: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 11: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0x10: return VK_BLEND_FACTOR_SRC1_COLOR;
    case 0x11: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
    case 0x12: return VK_BLEND_FACTOR_SRC1_ALPHA;
    case 0x13: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
    case 0x61: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x62: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x63: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x64: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default: {
        static uint8_t warned[256];
        if (!warned[f]++) LOG("[vk] unknown blend factor %#x\n", f);
        return VK_BLEND_FACTOR_ONE;
    }
    }
}

static VkBlendOp blend_op(uint8_t e) {
    switch (e) {
    case 2: return VK_BLEND_OP_SUBTRACT;
    case 3: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 4: return VK_BLEND_OP_MIN;
    case 5: return VK_BLEND_OP_MAX;
    default: return VK_BLEND_OP_ADD;
    }
}

static VkCompareOp compare_fn(uint8_t f) {
    switch (f) {
    case 1: return VK_COMPARE_OP_NEVER;
    case 2: return VK_COMPARE_OP_LESS;
    case 3: return VK_COMPARE_OP_EQUAL;
    case 4: return VK_COMPARE_OP_LESS_OR_EQUAL;
    case 5: return VK_COMPARE_OP_GREATER;
    case 6: return VK_COMPARE_OP_NOT_EQUAL;
    case 7: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    default: return VK_COMPARE_OP_ALWAYS;
    }
}

static VkStencilOp stencil_op(uint8_t o) {
    switch (o) {
    case 2: return VK_STENCIL_OP_ZERO;
    case 3: return VK_STENCIL_OP_REPLACE;
    case 4: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 5: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 6: return VK_STENCIL_OP_INVERT;
    case 7: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 8: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default: return VK_STENCIL_OP_KEEP;
    }
}

static int rt_kind(uint32_t f) {
    switch (f) {
    case 0x03: case 0x08: case 0x0B: case 0x0F: case 0x14: case 0x17: case 0x27: case 0x2C: case 0x2F: case 0x3E: return 2;
    case 0x04: case 0x09: case 0x0C: case 0x10: case 0x15: case 0x18: case 0x28: case 0x2D: case 0x30: return 1;
    default: return 0;
    }
}

// ================================================================== graphics pipelines
// Everything a pipeline bakes in, captured by value so it can be built on a worker thread.
#define ZERO_BINDING 16
typedef struct {
    Prog *prog;
    VkFormat color[8], depth, stencil;
    uint32_t ncolor, samples;
    uint32_t attr_fmt[32], attr_off[32], attr_bind[32];
    uint32_t attr_mask;
    uint32_t stride[17], divisor[17], used_streams;
    uint8_t blend[8][8];
    uint8_t blend_on, a2c, topo_class, poly_fill;
    uint32_t write_mask[8];
    uint8_t logic_op;  // [XCDE] T176: 0 off, else VkLogicOp + 1
    uint8_t raster_discard;  // Uses zeroed tail padding in existing variant records.
} PipeKey;

_Static_assert(sizeof(PipeKey) - offsetof(PipeKey, logic_op) == 4, "preserve the variant record layout");

typedef struct {
    PipeKey k; uint64_t hash; VkPipeline pipe; _Atomic int state;  // state: 0 building, 1 ready, 2 failed
    VkPipeline depth_pipe;
    bool depth_pipe_tried;
    VkPipeline material_pipe;
    bool material_pipe_tried;
    VkPipeline bounds_pipe;          // [XCDE] T-FB-BOUNDS: same vertex stage and state, a fragment stage that records bounds
    bool bounds_tried;
    uint64_t t_new, t_b0, t_b1;  // [XCDE] build-wait log: asked for / build started / ended (ns)
    uint8_t how, libs_new;       // 1 whole from the disk cache, 2 linked, 3 whole compile; libraries built for it (bit = kind)
                                 // (how: + 0x80 prewarmed, + 0x40 its optimized pipeline waits for its first draw - T218)
    _Atomic int jobs;            // [XCDE] build / optimize jobs queued for it (eviction leaves it alone meanwhile)
    uint64_t last_used;          // [XCDE] frame of its last draw (eviction: the least recently drawn go first)
    void *libs[4];               // [XCDE] T242: a linked pipeline's libraries (GplLib *, referenced until it is destroyed)
} Pipe;

// [XCDE] A draw that waited over 8 ms for its program or pipeline (a frame-time hitch): what it waited for. Program: ms
// from being asked for to its translation job starting (queue), getting the translator (lock), translating, compiling
// (SPIR-V the disk cache didn't have: new = a variant precompilation never produced); its shaders and key. Pipeline:
// queue, build, how and the libraries built for it (vi / pre = vertex shader native compile / fs = fragment shader
// native compile / fo). At most 400 lines a run. XCDE_BUILD_WAIT_MS: the threshold.
static uint64_t build_wait_min(void) {  // XCDE_BUILD_WAIT_MS=<ms>: the threshold (default 8)
    static uint64_t v;
    if (!v) { const char *e = getenv("XCDE_BUILD_WAIT_MS"); v = (uint64_t)((e ? atof(e) : 8.0) * 1e6); if (!v) v = 1; }
    return v;
}
static void build_wait_log(const Prog *p, const Pipe *pp, uint64_t waited) {
    static int n;
    if (n++ >= (getenv("XCDE_BUILD_WAIT_MS") ? 5000 : 400)) return;
    double ms = waited / 1e6;
    #define BW_MS(a, b) ((a) && (b) && (b) >= (a) ? ((b) - (a)) / 1e6 : -1.0)
    if (p) {
        uint32_t ai = 0, au = 0, rt = 0;
        for (int i = 0; i < 32; i++) { if (p->vkey.attr_kind[i] == 1) ai |= 1u << i; if (p->vkey.attr_kind[i] == 2) au |= 1u << i; }
        for (int i = 0; i < 8; i++) if (p->fkey.rt_kind[i]) rt |= (uint32_t)p->fkey.rt_kind[i] << (i * 2);
        LOG("[build-wait] program %.1f ms%s: queue %.1f lock %.1f translate %.1f compile %.1f (%d SPIR-V new) | vs %llx fs %llx gs %d |"
            " vkey int %x uint %x dm1 %d flip %d%d xfb %d | fkey rt %x tex_uint %x atest %d%c",
            ms, p->prewarmed ? " (prewarmed)" : "", BW_MS(p->t_new, p->t_x0), BW_MS(p->t_x0, p->t_xl), BW_MS(p->t_xl, p->t_x1),
            BW_MS(p->t_x1, p->t_c1), p->spv_new, (unsigned long long)p->code[0], (unsigned long long)p->code[1], p->gi != NULL,
            ai, au, p->vkey.depth_minus_one, p->vkey.flip_x, p->vkey.flip_y, p->vkey.xfb_n, rt, p->fkey.tex_uint, p->fkey.alpha_func, 10);
    } else {
        static const char *how[] = {"?", "cached", "linked", "whole"};
        int l = pp->libs_new;
        LOG("[build-wait] pipeline %.1f ms%s: queue %.1f build %.1f %s, new libs%s%s%s%s | prog vs %llx fs %llx%c",
            ms, pp->how & 0x80 ? " (prewarmed)" : "", BW_MS(pp->t_new, pp->t_b0), BW_MS(pp->t_b0, pp->t_b1), how[pp->how & 3],
            l & 1 ? " vi" : "", l & 2 ? " pre" : "", l & 4 ? " fs" : "", l & 8 ? " fo" : "",
            (unsigned long long)pp->k.prog->code[0], (unsigned long long)pp->k.prog->code[1], 10);
    }
    #undef BW_MS
}
static HTab pipe_tab = {.name = "pipeline"};  // [XCDE] T185 (grows: htab_slot)
static uint32_t pipe_count(void) { return pipe_tab.n; }

// [XCDE] T195: state Vulkan ignores is normalized before a key is hashed, so draws that differ only there share one
// pipeline (Mario Wonder: 18 % fewer). Same results by construction: a target with no channel written (or no fragment
// stage) has no blending; the advanced blend mode byte is never applied (audited); the alpha factors / equation of a
// target whose alpha isn't written, and the colour ones of a target whose RGB isn't written, give values that are
// discarded - set to the NVN defaults (ONE, ZERO, ADD). XCDE_CANON=0: off.
static inline void pipe_key_canon(PipeKey *k) {
    if (g_vk.eds3) {
        memset(k->write_mask, 0, sizeof k->write_mask);
        k->blend_on = 0;
        memset(k->blend, 0, sizeof k->blend);
        k->poly_fill = 1;
        return;
    }
    static int on = -1;
    if (__builtin_expect(on < 0, 0)) on = !(getenv("XCDE_CANON") && atoi(getenv("XCDE_CANON")) == 0);
    if (__builtin_expect(!on, 0)) return;
    if (__builtin_expect(k->prog && k->prog->no_fs, 0)) {
        memset(k->write_mask, 0, sizeof k->write_mask);
        k->blend_on = 0;
        memset(k->blend, 0, sizeof k->blend);
        return;
    }
    uint32_t m = k->blend_on;
    if (!m) {
        memset(k->blend, 0, sizeof k->blend);
        return;
    }
    while (m) {
        int i = __builtin_ctz(m);
        m &= m - 1u;
        uint8_t *b = k->blend[i];
        uint8_t wm = k->write_mask[i];
        if (!wm) {
            k->blend_on &= (uint8_t)~(1u << i);
            memset(b, 0, 8);
            continue;
        }
        b[7] = 0;
        if (!(wm & 8)) { b[3] = 2; b[4] = 1; b[6] = 1; }
        if (!(wm & 7)) { b[1] = 2; b[2] = 1; b[5] = 1; }
    }
}

// 32 bytes a step across 4 independent lanes (PipeKey is ~700 bytes, hashed per draw); in-memory tables only -
// hmix values are compared with stored constants (fragment-shader hashes) and must not change.
static uint64_t hash_words(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    uint64_t h0 = h, h1 = 0xC2B2AE3D27D4EB4Full ^ n, h2 = 0x165667B19E3779F9ull, h3 = 0x27D4EB2F165667C5ull;
    for (; n >= 32; n -= 32, b += 32) {
        uint64_t w[4];
        memcpy(w, b, 32);
        h0 = (h0 ^ w[0]) * 0x9E3779B97F4A7C15ull; h0 ^= h0 >> 29;
        h1 = (h1 ^ w[1]) * 0x9E3779B97F4A7C15ull; h1 ^= h1 >> 29;
        h2 = (h2 ^ w[2]) * 0x9E3779B97F4A7C15ull; h2 ^= h2 >> 29;
        h3 = (h3 ^ w[3]) * 0x9E3779B97F4A7C15ull; h3 ^= h3 >> 29;
#if defined(__x86_64__) && (defined(__clang__) || defined(__GNUC__))
        // Prevent SLP vectorization into emulated SSE2 64-bit multiply (pmuludq/psllq).
        __asm__("" : "+r"(h0), "+r"(h1), "+r"(h2), "+r"(h3));
#endif
    }
    h = h0 ^ (h1 * 0x9E3779B97F4A7C15ull) ^ (h2 * 0xC2B2AE3D27D4EB4Full) ^ (h3 * 0x165667B19E3779F9ull);
    for (; n >= 8; n -= 8, b += 8) { uint64_t w; memcpy(&w, b, 8); h = (h ^ w) * 0x9E3779B97F4A7C15ull; h ^= h >> 29; }
    for (; n; n--, b++) { h = (h ^ *b) * 0x100000001B3ull; }
    return h ^ (h >> 32);
}

static uint64_t hmix(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 0x100000001B3ull; }
    return h;
}

static VkPrimitiveTopology topo_class_base(uint8_t c) {
    return c == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : c == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}

// ---- [XCDE] T188: graphics pipeline libraries (VK_EXT_graphics_pipeline_library, g_vk.gpl)
// A pipeline is four pieces: vertex input (attributes, streams, topology class), pre-rasterization (vertex / geometry
// shader, polygon mode), fragment shader (+ multisample) and fragment output (target formats, blend, write masks). Each
// piece is built once per its own key and kept; a new combination is a fast link of four pieces (well under a
// millisecond) instead of a whole compile (10-100 ms on a fast CPU). The pipeline with whole-program optimization is
// then compiled on the low-priority queue and replaces the linked one; next session the disk cache returns it directly
// (first try: FAIL_ON_PIPELINE_COMPILE_REQUIRED). Same SPIR-V, same fixed-function state: the same results.
// LARECOMP_VK_GPL=0 (device.c): whole pipelines as before. Deterministic runs: whole pipelines, unless XCDE_GPL_DET=1
// (linked pipelines only, built synchronously - to compare captures).
typedef struct { uint64_t key; VkPipeline lib; _Atomic int state; uint64_t last_used; _Atomic int refs; } GplLib;
// (refs: linked pipelines alive that were made from it - NVIDIA's driver needs the libraries while they exist: one
// destroyed under a fast-linked pipeline crashed in the next draw)  // state 0 building, 1 ready, 2 failed, 3 evicted
#define GPL_TAB 16384
static GplLib gpl_tab[GPL_TAB];
static pthread_mutex_t gpl_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gpl_cond = PTHREAD_COND_INITIALIZER;
static pthread_rwlock_t gpl_rw = PTHREAD_RWLOCK_INITIALIZER;  // [XCDE] T242: links hold it shared, library eviction exclusive
static struct { VkPipeline p; uint64_t seq; void *libs[4]; } gpl_dead[1024];  // replaced linked pipelines (render thread frees them)
static int gpl_ndead;

static const VkDynamicState DYN_VI[] = {VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE};
static const VkDynamicState DYN_PRE[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS,
                                         VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE};
static const VkDynamicState DYN_PRE_EDS3[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS,
                                              VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
                                              VK_DYNAMIC_STATE_POLYGON_MODE_EXT};
static const VkDynamicState DYN_FS[] = {VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
                                        VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
                                        VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
                                        VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP};
static const VkDynamicState DYN_FO[] = {VK_DYNAMIC_STATE_BLEND_CONSTANTS};
static const VkDynamicState DYN_FO_EDS3[] = {VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT,
                                             VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT, VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT};

// The library for `key` (kind in its top bits), built by `make` if nobody has it yet; another thread building the same
// key is waited for. VK_NULL_HANDLE: failed.
static _Thread_local uint8_t tl_libs_new;  // (build-wait log: libraries this thread built, bit = kind)
static _Atomic uint64_t gpl_libs_total;  // [XCDE] T212: libraries in memory (T242: evicted over the budget, lib_evict)
// [XCDE] T212: libraries are prebuilt ahead only while fewer than a budget are in memory (~90 KB each, measured: one
// area's ~3,500 libraries ~ +320 MB): 12,000 with 24 GB of RAM or more, 6,000 from 12 GB, else 3,000.
// XCDE_LIB_BUDGET=<n>. Libraries a draw needs are still built on demand past it.
static uint64_t lib_budget(void) {
    static uint64_t budget;
    if (!budget) {
        const char *e = getenv("XCDE_LIB_BUDGET");
        int mb = SDL_GetSystemRAM();
        budget = e ? strtoull(e, NULL, 10) : mb >= 24000 ? 12000 : mb >= 12000 ? 6000 : 3000;
        if (!budget) budget = 1;
    }
    return budget;
}
static bool prebuild_room(void) { return atomic_load(&gpl_libs_total) < lib_budget(); }
static VkPipeline gpl_get_e(uint64_t key, VkResult (*make)(const PipeKey *, VkPipeline *), const PipeKey *k, GplLib **ent);
static VkPipeline gpl_get(uint64_t key, VkResult (*make)(const PipeKey *, VkPipeline *), const PipeKey *k) {
    return gpl_get_e(key, make, k, NULL);
}
static VkPipeline gpl_get_e(uint64_t key, VkResult (*make)(const PipeKey *, VkPipeline *), const PipeKey *k, GplLib **ent) {
    if (!key) key = 1;
    uint32_t i = (uint32_t)(key ^ (key >> 29)) & (GPL_TAB - 1);
    uint64_t now = renderer_present_count();
    GplLib *tomb = NULL;  // [XCDE] T242: the first evicted entry on the way (a new key may take it)
    pthread_mutex_lock(&gpl_lock);
    for (int n = 0; n < GPL_TAB; n++, i = (i + 1) & (GPL_TAB - 1)) {
        GplLib *e = &gpl_tab[i];
        if (e->key == key && atomic_load(&e->state) != 3) {
            while (atomic_load(&e->state) == 0) pthread_cond_wait(&gpl_cond, &gpl_lock);
            e->last_used = now;
            pthread_mutex_unlock(&gpl_lock);
            if (ent) *ent = e;
            return atomic_load(&e->state) == 1 ? e->lib : VK_NULL_HANDLE;
        }
        if (e->key && atomic_load(&e->state) == 3 && !tomb) tomb = e;
        if (!e->key || n == GPL_TAB - 1) {
            if (tomb) e = tomb;  // (the key is in no other slot: the probe reached an empty one)
            else if (e->key) break;  // (table full)
            e->key = key;
            e->last_used = now;
            atomic_store(&e->state, 0);
            pthread_mutex_unlock(&gpl_lock);
            VkPipeline lib = VK_NULL_HANDLE;
            tl_libs_new |= (uint8_t)(1u << (key >> 62));
            VkResult r = make(k, &lib);
            pthread_mutex_lock(&gpl_lock);
            e->lib = lib;
            atomic_store(&e->state, r == VK_SUCCESS ? 1 : 2);
            pthread_cond_broadcast(&gpl_cond);
            pthread_mutex_unlock(&gpl_lock);
            if (ent) *ent = e;
            if (r == VK_SUCCESS) { atomic_fetch_add(&stat_gpl_libs, 1); atomic_fetch_add(&gpl_libs_total, 1); }
            else { static int nl; if (nl++ < 10) LOG("[vk] pipeline library failed: %d (kind %llu)\n", r, (unsigned long long)(key >> 62)); }
            return r == VK_SUCCESS ? lib : VK_NULL_HANDLE;
        }
    }
    pthread_mutex_unlock(&gpl_lock);
    return VK_NULL_HANDLE;  // (table full)
}

static VkResult gpl_make(const VkGraphicsPipelineCreateInfo *base, VkGraphicsPipelineLibraryFlagsEXT what, VkPipeline *out) {
    VkGraphicsPipelineLibraryCreateInfoEXT gl = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT,
                                                 .pNext = base->pNext, .flags = what};
    VkGraphicsPipelineCreateInfo pi = *base;
    pi.pNext = &gl;
    // [XCDE] #7: the fragment and output libraries must agree with the pass's feedback layout.
    if (g_vk.feedback_loop && (what & (VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT |
                                       VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT)))
        pi.flags |= VK_PIPELINE_CREATE_COLOR_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT;
    // [XCDE] T212: no RETAIN_LINK_TIME_OPTIMIZATION_INFO: nothing links these with link-time optimization (the optimized
    // pipeline that replaces a linked one is compiled whole, gpl_optimize), and the retained info made each library
    // ~180 KB (one area's ~3,500 libraries: +630 MB of process memory, never freed). XCDE_GPL_RETAIN=1: keep it.
    static int retain = -1;
    if (retain < 0) retain = getenv("XCDE_GPL_RETAIN") && atoi(getenv("XCDE_GPL_RETAIN")) != 0;
    pi.flags |= VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | (retain ? VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT : 0);
    return vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, out);
}

static VkResult gpl_vi(const PipeKey *k, VkPipeline *out) {
    VkVertexInputAttributeDescription va[32];
    VkVertexInputBindingDescription vb[17];
    VkVertexInputBindingDivisorDescriptionEXT vd[17];
    uint32_t na = 0, nb = 0, nd = 0;
    for (int i = 0; i < 32; i++)
        if (k->attr_mask & (1u << i)) va[na++] = (VkVertexInputAttributeDescription){(uint32_t)i, k->attr_bind[i], k->attr_fmt[i], k->attr_off[i]};
    for (uint32_t s = 0; s < 17; s++) {
        if (!(k->used_streams & (1u << s))) continue;
        bool inst = k->divisor[s] != 0;
        vb[nb++] = (VkVertexInputBindingDescription){s, k->stride[s], inst ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
        if (inst && k->divisor[s] > 1 && g_vk.divisor) vd[nd++] = (VkVertexInputBindingDivisorDescriptionEXT){s, k->divisor[s]};
    }
    VkPipelineVertexInputDivisorStateCreateInfoEXT dvi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT,
                                                          .vertexBindingDivisorCount = nd, .pVertexBindingDivisors = vd};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, .pNext = nd ? &dvi : NULL,
                                               .vertexBindingDescriptionCount = nb, .pVertexBindingDescriptions = vb,
                                               .vertexAttributeDescriptionCount = na, .pVertexAttributeDescriptions = va};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = topo_class_base(k->topo_class)};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = sizeof DYN_VI / sizeof DYN_VI[0], .pDynamicStates = DYN_VI};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pVertexInputState = &vi,
                                       .pInputAssemblyState = &ia, .pDynamicState = &dy};
    return gpl_make(&pi, VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT, out);
}

static VkResult gpl_pre(const PipeKey *k, VkPipeline *out) {
    VkPipelineShaderStageCreateInfo st[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = k->prog->vs, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_GEOMETRY_BIT, .module = k->prog->gs, .pName = "main"}};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = k->poly_fill ? VK_POLYGON_MODE_FILL : VK_POLYGON_MODE_LINE, .lineWidth = 1};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = g_vk.eds3 ? (uint32_t)(sizeof DYN_PRE_EDS3 / sizeof DYN_PRE_EDS3[0]) : (uint32_t)(sizeof DYN_PRE / sizeof DYN_PRE[0]),
                                           .pDynamicStates = g_vk.eds3 ? DYN_PRE_EDS3 : DYN_PRE};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = k->prog->gs ? 2 : 1,
                                       .pStages = st, .pViewportState = &vs, .pRasterizationState = &rs, .pDynamicState = &dy,
                                       .layout = k->prog->layout};
    return gpl_make(&pi, VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT, out);
}

static VkResult gpl_fs(const PipeKey *k, VkPipeline *out) {
    VkPipelineShaderStageCreateInfo st = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
                                          .module = k->prog->fs, .pName = "main"};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = (VkSampleCountFlagBits)k->samples, .alphaToCoverageEnable = k->a2c};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = sizeof DYN_FS / sizeof DYN_FS[0], .pDynamicStates = DYN_FS};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 1, .pStages = &st,
                                       .pMultisampleState = &ms, .pDepthStencilState = &ds, .pDynamicState = &dy, .layout = k->prog->layout};
    return gpl_make(&pi, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT, out);
}

static VkResult gpl_fo(const PipeKey *k, VkPipeline *out) {
    VkPipelineColorBlendAttachmentState cba[8] = {0};
    for (uint32_t i = 0; i < k->ncolor; i++) {
        cba[i].colorWriteMask = k->prog->no_fs ? 0 : k->write_mask[i];
        if ((k->blend_on >> i) & 1) {
            const uint8_t *b = k->blend[i];
            cba[i].blendEnable = VK_TRUE;
            cba[i].srcColorBlendFactor = blend_factor(b[1]);
            cba[i].dstColorBlendFactor = blend_factor(b[2]);
            cba[i].srcAlphaBlendFactor = blend_factor(b[3]);
            cba[i].dstAlphaBlendFactor = blend_factor(b[4]);
            cba[i].colorBlendOp = blend_op(b[5]);
            cba[i].alphaBlendOp = blend_op(b[6]);
        }
    }
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .attachmentCount = k->ncolor, .pAttachments = cba,
                                              .logicOpEnable = k->logic_op != 0, .logicOp = k->logic_op ? (VkLogicOp)(k->logic_op - 1) : VK_LOGIC_OP_COPY};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = (VkSampleCountFlagBits)k->samples, .alphaToCoverageEnable = k->a2c};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = g_vk.eds3 ? (uint32_t)(sizeof DYN_FO_EDS3 / sizeof DYN_FO_EDS3[0]) : (uint32_t)(sizeof DYN_FO / sizeof DYN_FO[0]),
                                           .pDynamicStates = g_vk.eds3 ? DYN_FO_EDS3 : DYN_FO};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = k->ncolor,
                                        .pColorAttachmentFormats = k->color, .depthAttachmentFormat = k->depth,
                                        .stencilAttachmentFormat = k->stencil};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .pColorBlendState = &cb,
                                       .pMultisampleState = &ms, .pDynamicState = &dy};
    return gpl_make(&pi, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT, out);
}

// The four pieces of k, linked (no link-time optimization: the fast path).
// [XCDE] T211: the pre-rasterization / fragment-shader library keys (shared by gpl_link and the prebuild below)
static uint64_t gpl_key_pre(const PipeKey *k) {
    uint64_t w[4] = {(uint64_t)(uintptr_t)k->prog->vs, (uint64_t)(uintptr_t)k->prog->gs, (uint64_t)(uintptr_t)k->prog->layout, k->poly_fill};
    return (hash_words(0xC2B2AE3D27D4EB4Full, w, sizeof w) & ~(3ull << 62)) | (1ull << 62);
}
static uint64_t gpl_key_fs(const PipeKey *k) {
    uint64_t w[4] = {(uint64_t)(uintptr_t)k->prog->fs, (uint64_t)(uintptr_t)k->prog->layout, k->samples, k->a2c};
    return (hash_words(0x165667B19E3779F9ull, w, sizeof w) & ~(3ull << 62)) | (2ull << 62);
}
static bool gpl_ready(uint64_t key) {  // (the library is built and in memory; no waiting)
    if (!key) key = 1;
    uint32_t i = (uint32_t)(key ^ (key >> 29)) & (GPL_TAB - 1);
    bool r = false;
    pthread_mutex_lock(&gpl_lock);
    for (int n = 0; n < GPL_TAB; n++, i = (i + 1) & (GPL_TAB - 1)) {
        GplLib *e = &gpl_tab[i];
        if (e->key == key) { r = atomic_load(&e->state) == 1; break; }
        if (!e->key) break;
    }
    pthread_mutex_unlock(&gpl_lock);
    return r;
}
// [XCDE] T211: a program the game registered (loading screen) gets its shader libraries built ahead on the workers, for
// the fill mode / sample count almost every draw uses: its first draws then only link (vertex input and fragment output
// pieces have no shaders: cheap) instead of compiling or loading a whole pipeline from the driver cache (2-60 ms each,
// the "load burst" and new-area hitches of the [hitch] log). Discrete GPUs only (the libraries stay in memory).
static void gpl_prebuild(void *arg) {
    Prog *pr = arg;
    if (atomic_load(&pr->state) != 1 || !pr->vs || !pr->layout || !prebuild_room()) return;
    PipeKey k;
    memset(&k, 0, sizeof k);
    k.prog = pr; k.poly_fill = 1; k.samples = 1;
    gpl_get(gpl_key_pre(&k), gpl_pre, &k);
    if (pr->fs) gpl_get(gpl_key_fs(&k), gpl_fs, &k);
}
static bool prebuild_libs_on(void);
// [XCDE] T212: pipelines are linked from the shader libraries (built if missing, waited for if being built) rather
// than loaded whole from the driver cache, and the recorded variants' pipelines aren't built ahead (only their
// libraries): a program's libraries serve all its pipelines. Measured: an area's first frame waited 0.8 - 1.3 s for
// ~600 pipelines loaded whole one by one on the render thread (2-5 ms each). With libraries prebuilt (on a discrete
// GPU) or XCDE_PREWARM_WHOLE=1: whole pipelines first as before.
static bool link_first(void) {
    static int on = -1;
    if (on < 0) on = prebuild_libs_on() && !(getenv("XCDE_PREWARM_WHOLE") && atoi(getenv("XCDE_PREWARM_WHOLE")) != 0);
    return on;
}
// [XCDE] T218: whole pipelines built ahead (no pipeline libraries / integrated GPU) stay in memory: ~230 KB each
// (NVIDIA, measured: 2,771 -> 7,185 of them on the coldroot route once no registration was dropped, +975 MB). Below
// 24 GB of RAM they are built for the first programs of each registration batch only, as before T218 (when the queue
// kept 256): 256 below 12 GB, 768 below 24 GB. XCDE_WHOLE_BATCH=<n>.
static int whole_batch_max(void) {
    static int v;
    if (!v) {
        const char *e = getenv("XCDE_WHOLE_BATCH");
        int mb = SDL_GetSystemRAM();
        v = e ? atoi(e) : mb >= 24000 ? 1 << 30 : mb >= 12000 ? 768 : 256;
        if (v <= 0) v = 1;
    }
    return v;
}
// [XCDE] T218 (prewarm_drain): with 24 GB of RAM or more (the linked pipelines: ~+260 MB for one area, measured;
// the area's first frame 231 -> 195 ms). XCDE_PRELINK=0/1.
static bool prelink_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("XCDE_PRELINK"); on = e ? atoi(e) != 0 : SDL_GetSystemRAM() >= 24000; }
    return on;
}
// [XCDE] T212: the same for a program with recorded variants (cache/variants.bin, the seed), once per fill mode /
// sample count / alpha-to-coverage its variants use. Before, those programs only got their recorded pipelines queued
// whole: their libraries were never in memory, so every new state combination met in play went the slow route (a
// whole pipeline from the driver cache, 2-3 ms each; ~280 at once when an enemy / effect first appeared: 110-226 ms
// frames in the user's log). With the libraries ready it is a link (~0.3 ms).
typedef struct { Prog *pr; uint8_t poly_fill, samples, a2c; } LibJob;
static void gpl_prebuild_variant(void *arg) {
    LibJob *j = arg;
    Prog *pr = j->pr;
    if (atomic_load(&pr->state) == 1 && pr->vs && pr->layout && prebuild_room()) {
        PipeKey k;
        memset(&k, 0, sizeof k);
        k.prog = pr; k.poly_fill = j->poly_fill; k.samples = j->samples; k.a2c = j->a2c;
        gpl_get(gpl_key_pre(&k), gpl_pre, &k);
        if (pr->fs) gpl_get(gpl_key_fs(&k), gpl_fs, &k);
    }
    free(j);
}

static void libs_release(void *libs[4]) {
    for (int i = 0; i < 4; i++) if (libs[i]) { atomic_fetch_sub(&((GplLib *)libs[i])->refs, 1); libs[i] = NULL; }
}
static VkResult gpl_link(const PipeKey *k, VkPipeline *out, void *ents[4]) {
    uint64_t kv = 0x9E3779B97F4A7C15ull, kp, kf, ko;
    {   // vertex input: attributes, streams, topology class
        uint32_t w[32 * 3 + 17 * 2 + 3], n = 0;
        w[n++] = k->attr_mask; w[n++] = k->used_streams; w[n++] = k->topo_class;
        for (int i = 0; i < 32; i++) if (k->attr_mask & (1u << i)) { w[n++] = k->attr_fmt[i]; w[n++] = k->attr_off[i]; w[n++] = k->attr_bind[i]; }
        for (int s = 0; s < 17; s++) if (k->used_streams & (1u << s)) { w[n++] = k->stride[s]; w[n++] = k->divisor[s]; }
        kv = hash_words(kv, w, n * 4);
    }
    kp = gpl_key_pre(k);
    kf = gpl_key_fs(k);
    {   uint32_t w[8 + 3 + 3 + 16 + 8], n = 0;
        w[n++] = k->ncolor; w[n++] = k->depth; w[n++] = k->stencil; w[n++] = k->samples; w[n++] = k->a2c; w[n++] = k->prog->no_fs;
        w[n++] = k->blend_on; w[n++] = k->logic_op;
        for (uint32_t i = 0; i < k->ncolor && i < 8; i++) { w[n++] = k->color[i]; w[n++] = k->write_mask[i]; }
        ko = hash_words(0x27D4EB2F165667C5ull, w, n * 4);
        for (uint32_t i = 0; i < k->ncolor && i < 8; i++) if ((k->blend_on >> i) & 1) ko = hash_words(ko, k->blend[i], 8);
    }
    // (kind in the top two bits: the four tables share one hash table)
    pthread_rwlock_rdlock(&gpl_rw);  // [XCDE] T242: no library eviction while their handles are in use
    GplLib *e[4] = {0};
    VkPipeline libs[4] = {gpl_get_e((kv & ~(3ull << 62)) | (0ull << 62), gpl_vi, k, &e[0]), gpl_get_e(kp, gpl_pre, k, &e[1]),
                          gpl_get_e(kf, gpl_fs, k, &e[2]), gpl_get_e((ko & ~(3ull << 62)) | (3ull << 62), gpl_fo, k, &e[3])};
    VkResult r = VK_ERROR_UNKNOWN;
    if (libs[0] && libs[1] && libs[2] && libs[3]) {
        VkPipelineLibraryCreateInfoKHR li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR, .libraryCount = 4, .pLibraries = libs};
        VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &li, .layout = k->prog->layout};
        if (g_vk.feedback_loop) pi.flags |= VK_PIPELINE_CREATE_COLOR_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT;  // [XCDE] #7
        r = vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, out);
        if (r == VK_SUCCESS)  // (counted before the shared lock goes: eviction only takes unreferenced libraries)
            for (int i = 0; i < 4; i++) { atomic_fetch_add(&e[i]->refs, 1); ents[i] = e[i]; }
    }
    pthread_rwlock_unlock(&gpl_rw);
    return r;
}

static VkResult pipeline_whole(const PipeKey *k, VkPipelineCreateFlags flags, VkPipeline *out);

// low-priority job: the optimized whole pipeline replaces the linked one (the render thread frees the old one once
// every submission that may use it has completed: gpl_reap)
static bool gpl_optimize_on(void) {  // [XCDE] T242 measurement: XCDE_GPL_OPTIMIZE=0 keeps the fast-linked pipelines
    static int on = -1;
    if (on < 0) on = !(getenv("XCDE_GPL_OPTIMIZE") && atoi(getenv("XCDE_GPL_OPTIMIZE")) == 0);
    return on;
}
static void gpl_optimize_(void *arg);
static void gpl_optimize(void *arg) { gpl_optimize_(arg); atomic_fetch_sub(&((Pipe *)arg)->jobs, 1); }
static void gpl_optimize_(void *arg) {
    Pipe *pp = arg;
    VkPipeline p = VK_NULL_HANDLE;
    if (pipeline_whole(&pp->k, 0, &p) != VK_SUCCESS) return;  // (the linked one stays)
    pthread_mutex_lock(&gpl_lock);
    if (gpl_ndead == 1024) { pthread_mutex_unlock(&gpl_lock); vkDestroyPipeline(g_vk.dev, p, NULL); return; }  // (keep the linked one)
    VkPipeline old = pp->pipe;
    __atomic_store_n(&pp->pipe, p, __ATOMIC_RELEASE);
    gpl_dead[gpl_ndead].p = old;
    memcpy(gpl_dead[gpl_ndead].libs, pp->libs, sizeof pp->libs);
    memset(pp->libs, 0, sizeof pp->libs);
    gpl_dead[gpl_ndead++].seq = 0;  // (stamped by the render thread)
    pthread_mutex_unlock(&gpl_lock);
    atomic_fetch_add(&stat_gpl_opt, 1);
}

// [XCDE] Pipeline eviction. Pipelines were never destroyed: a 2 h 19 min soak across every map went from 5,680 to
// 21,081 and the process from 6.1 to 11.4 GB (~0.32 MB of driver memory each) - past what an 8 GB PC has. Over
// XCDE_PIPE_BUDGET live pipelines (0 = never evict; default by RAM, T241/T268: a quarter of RAM at 0.32 MB each, so
// ~6400 with 8 GB, ~9500 with 12 GB, 24000 at 32 GB and up - every PC gets a cap, pipelines pile up with 32 GB too),
// the ones not drawn for XCDE_PIPE_MIN_AGE frames
// (default 3600, ~1-2 min) go, least recently drawn first, down to 90 % of the budget. Only ready ones with no build /
// optimize job queued; the Pipe stays in the table (jobs and keys point at it) with state 3, and its VkPipeline is
// destroyed once the GPU is past every list recorded so far. A later draw builds it again (whole from the driver's
// cache, or linked: ~0.3 ms) - and an area's loading screen prewarms its pipelines anyway.
static uint64_t stat_pipe_evicted, stat_pipe_rebuilt;
static uint32_t pipe_live;  // (ready or building: not evicted)
static struct { VkPipeline p, depth, material, bounds; uint64_t seq; void *libs[4]; } *pe_dead;
static size_t pe_ndead, pe_cap;
static int pe_cmp(const void *a, const void *b) {
    uint64_t x = (*(Pipe *const *)a)->last_used, y = (*(Pipe *const *)b)->last_used;
    return x < y ? -1 : x > y;
}
// [XCDE] T242: the GPL libraries are what grew in long sessions (35 min over the battle tour: +465 MB with them, +63 MB
// with LARECOMP_VK_GPL=0; pipelines themselves freed ~0.025 MB each when evicted). Over the library budget (lib_room's,
// by RAM: 12,000 / 6,000 / 3,000) the ones no link asked for in min_age frames are destroyed, least recently used first,
// to 90 %: a linked pipeline does not need its libraries any more, and a later link builds them again. Only when no
// link is using library handles (the shared gpl_rw; otherwise next round) - the render thread never waits.
static uint64_t lib_budget(void);
static uint64_t stat_lib_evicted;
static int le_cmp(const void *a, const void *b) {
    uint64_t x = (*(GplLib *const *)a)->last_used, y = (*(GplLib *const *)b)->last_used;
    return x < y ? -1 : x > y;
}
static void lib_evict(uint64_t now, uint64_t min_age) {
    uint64_t total = atomic_load(&gpl_libs_total), budget = lib_budget();
    if (total <= budget || pthread_rwlock_trywrlock(&gpl_rw)) return;
    pthread_mutex_lock(&gpl_lock);
    static GplLib *c[GPL_TAB];
    uint32_t nc = 0;
    for (uint32_t i = 0; i < GPL_TAB; i++)
        if (gpl_tab[i].key && atomic_load(&gpl_tab[i].state) == 1 && gpl_tab[i].lib && !atomic_load(&gpl_tab[i].refs) &&
            gpl_tab[i].last_used + min_age < now)
            c[nc++] = &gpl_tab[i];
    qsort(c, nc, sizeof *c, le_cmp);
    // [XCDE] Issue #261: cap per-call library destruction and destroy handles outside gpl_rw/gpl_lock
    // (matching pipe_evict/gpl_reap) so evicting hundreds of GPL libraries never stalls vk-render or workers.
    enum { MAX_LIB_DESTROY = 16 };
    uint64_t want = total - budget * 9 / 10, n = want < nc ? want : nc;
    if (n > MAX_LIB_DESTROY) n = MAX_LIB_DESTROY;
    VkPipeline dead[MAX_LIB_DESTROY];
    for (uint64_t i = 0; i < n; i++) {
        dead[i] = c[i]->lib;
        c[i]->lib = VK_NULL_HANDLE;
        atomic_store(&c[i]->state, 3);
    }
    atomic_fetch_sub(&gpl_libs_total, n);
    pthread_mutex_unlock(&gpl_lock);
    pthread_rwlock_unlock(&gpl_rw);
    for (uint64_t i = 0; i < n; i++)
        vkDestroyPipeline(g_vk.dev, dead[i], NULL);  // (libraries are never bound: no GPU work uses them)
    if (n) {
        stat_lib_evicted += n;
        static int nlog;
        if (nlog++ < 20 || nlog % 100 == 0)
            LOG("[vk] library eviction: %llu not used for %llu+ frames destroyed (%llu left, budget %llu; %llu so far)\n",
                (unsigned long long)n, (unsigned long long)min_age, (unsigned long long)(total - n), (unsigned long long)budget,
                (unsigned long long)stat_lib_evicted);
    }
}

static void pipe_evict(void) {  // (render thread, post-present)
    if (pe_ndead) {
        uint64_t done = vk_completed_seq();
        size_t k = 0;
        int destroyed = 0;
        const int max_destroy = 16;  // [XCDE] incremental pipeline destroy to prevent frame hitches
        for (size_t i = 0; i < pe_ndead; i++)
            if (pe_dead[i].seq <= done && destroyed < max_destroy) {
                vkDestroyPipeline(g_vk.dev, pe_dead[i].p, NULL);
                if (pe_dead[i].depth) vkDestroyPipeline(g_vk.dev, pe_dead[i].depth, NULL);
                if (pe_dead[i].material) vkDestroyPipeline(g_vk.dev, pe_dead[i].material, NULL);
                if (pe_dead[i].bounds) vkDestroyPipeline(g_vk.dev, pe_dead[i].bounds, NULL);
                libs_release(pe_dead[i].libs);
                destroyed++;
            } else pe_dead[k++] = pe_dead[i];
        pe_ndead = k;
    }
    static int budget = -1, min_age;
    static uint64_t next, next_budget_check;
    static bool mem_pressure;
    if (budget < 0) {
        const char *e = getenv("XCDE_PIPE_BUDGET"), *a = getenv("XCDE_PIPE_MIN_AGE");
        int ram = SDL_GetSystemRAM();  // (MB)
        // [XCDE] T268: a pipeline costs ~0.32 MB of driver memory (T241), so the old count thresholds were really memory
        // thresholds - and a 12 GB PC landed on the 16 GB tier (16000 = ~5 GB) while that same RAM also holds the game's
        // 3.2 GB guest heap, the textures (400-500 MB), the shader pack and Windows. That is issue #94's "RAM nearly
        // full", and on an iGPU (shared memory) it is the whole machine. A quarter of RAM at 0.32 MB (8/25) MB each is
        // ram * 25 / 32 pipelines: 8 GB -> 6400, 12 GB -> 9539, 24 GB -> 19200, 32 GB -> 24000 (as before).
        budget = e ? atoi(e) : ram * 25 / 32;
        if (!e) {  // (the bounds guard the RAM-derived default; the env override means what it says)
            if (budget < 2000) budget = 2000;  // (a floor: below this the eviction churns more than it saves)
            if (budget > 24000) budget = 24000;
        }
        LOG("[vk] pipeline budget %d (~%d MB of driver memory, %d MB of RAM)%c", budget, budget * 8 / 25, ram, 10);
        min_age = a ? atoi(a) : 3600;
    }
    uint64_t now = renderer_present_count();
    if (now < next) return;
    next = now + 30;  // (at most twice a second at 60 fps)
    lib_evict(now, (uint64_t)min_age);  // (its own budget: XCDE_LIB_BUDGET)
    if (budget <= 0) return;
    pipe_live = 0;
    for (uint32_t i = 0; i < pipe_tab.cap; i++) {
        Pipe *pp = pipe_tab.e[i].val;
        if (pp && atomic_load(&pp->state) != 3) pipe_live++;
    }
    if (now >= next_budget_check && g_vk.props.deviceType != VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) {
        next_budget_check = now + 240;  // [XCDE] throttle driver memory-budget ioctl (~4 s at 60 fps)
        VmaBudget heaps[VK_MAX_MEMORY_HEAPS];
        VkPhysicalDeviceMemoryProperties memory = g_vk.memory_props;
        vmaGetHeapBudgets(g_vk.vma, heaps);
        mem_pressure = false;
        for (uint32_t i = 0; i < memory.memoryHeapCount; ++i)
            if (heaps[i].budget && heaps[i].usage > heaps[i].budget - heaps[i].budget / 10) {
                mem_pressure = true; break;
            }
    }
    int effective_budget = mem_pressure ? (budget * 3 / 4) : budget;
    if (effective_budget < 1) effective_budget = 1;
    if (pipe_live <= (uint32_t)effective_budget) return;
    Pipe **c = malloc(pipe_live * sizeof *c);
    if (!c) return;
    uint32_t nc = 0;
    for (uint32_t i = 0; i < pipe_tab.cap; i++) {
        Pipe *pp = pipe_tab.e[i].val;
        if (pp && atomic_load(&pp->state) == 1 && !atomic_load(&pp->jobs) && pp->pipe && pp->last_used + (uint64_t)min_age < now)
            c[nc++] = pp;
    }
    qsort(c, nc, sizeof *c, pe_cmp);
    uint32_t want = pipe_live - (uint32_t)effective_budget * 9 / 10, n = want < nc ? want : nc;
    uint64_t seq = vk_pending_seq();  // (lists recorded until now may use them)
    for (uint32_t i = 0; i < n; i++) {
        if (pe_ndead == pe_cap) {
            size_t next_cap = pe_cap ? pe_cap * 2 : 1024;
            void *next_dead = realloc(pe_dead, next_cap * sizeof *pe_dead);
            if (!next_dead) { n = i; break; } // keep existing handles alive if retirement bookkeeping cannot grow
            pe_dead = next_dead; pe_cap = next_cap;
        }
        pe_dead[pe_ndead].p = c[i]->pipe;
        pe_dead[pe_ndead].depth = c[i]->depth_pipe;
        pe_dead[pe_ndead].material = c[i]->material_pipe;
        pe_dead[pe_ndead].bounds = c[i]->bounds_pipe;
        memcpy(pe_dead[pe_ndead].libs, c[i]->libs, sizeof c[i]->libs);
        memset(c[i]->libs, 0, sizeof c[i]->libs);
        pe_dead[pe_ndead++].seq = seq;
        c[i]->pipe = VK_NULL_HANDLE;
        c[i]->depth_pipe = VK_NULL_HANDLE;
        c[i]->depth_pipe_tried = false;
        c[i]->material_pipe = VK_NULL_HANDLE;
        c[i]->material_pipe_tried = false;
        c[i]->bounds_pipe = VK_NULL_HANDLE;
        c[i]->bounds_tried = false;
        atomic_store(&c[i]->state, 3);
    }
    free(c);
    if (n) {
        ss.known &= ~SS_PIPE;  // (a new pipeline may get a destroyed one's handle: bind again)
        pipe_live -= n;
        stat_pipe_evicted += n;
        static int nlog;
        if (nlog++ < 20 || nlog % 100 == 0)
            LOG("[vk] pipeline eviction: %u not drawn for %d+ frames destroyed (%u live, budget %d; %llu evicted, %llu rebuilt so far)\n",
                n, min_age, pipe_live, budget, (unsigned long long)stat_pipe_evicted, (unsigned long long)stat_pipe_rebuilt);
    }
}

static void gpl_reap(void) {  // (render thread, post-present)
    if (!__atomic_load_n(&gpl_ndead, __ATOMIC_RELAXED)) return;
    uint64_t done = vk_completed_seq(), pend = vk_pending_seq();
    pthread_mutex_lock(&gpl_lock);
    int k = 0, destroyed = 0;
    const int max_destroy = 16;  // [XCDE] incremental pipeline destroy to prevent frame hitches
    for (int i = 0; i < gpl_ndead; i++) {
        if (!gpl_dead[i].seq) gpl_dead[i].seq = pend;  // draws recorded until now may still use it
        if (gpl_dead[i].seq <= done && destroyed < max_destroy) {
            vkDestroyPipeline(g_vk.dev, gpl_dead[i].p, NULL);
            libs_release(gpl_dead[i].libs);
            destroyed++;
        } else gpl_dead[k++] = gpl_dead[i];
    }
    gpl_ndead = k;
    pthread_mutex_unlock(&gpl_lock);
}

// [XCDE] GitHub #39: running totals for the performance overlay (ns, never reset): time the CPU blocked on the GPU
// timeline (vk_wait_seq) and on shader / pipeline builds (wait_ready). Stats only: torn reads are harmless.
void vk_overlay_wait_totals(uint64_t *gpu_wait_ns, uint64_t *shader_wait_ns) {
    *gpu_wait_ns = cum_wait;
    *shader_wait_ns = hc_wait_ns;
}

void vk_hitch_counters(uint64_t c[9]) {
    c[0] = hc_wait_ns; c[1] = hc_wait_n; c[2] = atomic_load(&hc_cached_ns); c[3] = atomic_load(&hc_cached_n);
    c[4] = atomic_load(&hc_link_ns); c[5] = atomic_load(&hc_link_n); c[6] = atomic_load(&hc_whole_ns); c[7] = atomic_load(&hc_whole_n);
    c[8] = hc_upload;
}

static void build_pipeline_(void *arg);
static void build_pipeline(void *arg) { build_pipeline_(arg); atomic_fetch_sub(&((Pipe *)arg)->jobs, 1); }
static void build_pipeline_(void *arg) {
    Pipe *pp = arg;
    static int det_gpl = -1;
    if (det_gpl < 0) det_gpl = getenv("XCDE_GPL_DET") != NULL;
    VkPipeline p = VK_NULL_HANDLE;
    VkResult r;
    {   // [XCDE] T240 test: XCDE_TEST_SLOW_BUILD=<ms> - every pipeline build takes that much longer, so draws wait for
        // theirs as on a cold first viewing (Shulk's head missing for 2 frames after 9 build waits, lab scene)
        static int slow = -1;
        if (slow < 0) slow = getenv("XCDE_TEST_SLOW_BUILD") ? atoi(getenv("XCDE_TEST_SLOW_BUILD")) : 0;
        if (slow > 0) SDL_Delay((uint32_t)slow);
    }
    pp->t_b0 = SDL_GetTicksNS();
    tl_libs_new = 0;
    // The discard pipeline ends after pre-rasterization and needs no fragment libraries.
    if (!pp->k.raster_discard && g_vk.gpl && (!sync_shaders() || det_gpl)) {
        // a whole pipeline the disk cache already holds: no compile
        // [XCDE] T211: link first when the shader libraries are already in memory (~0.3 ms; a whole pipeline from the
        // driver cache took 2-21 ms on NVIDIA Windows): the optimized one replaces it from the low-priority queue as for any link
        bool libs_ready = !det_gpl && (link_first() || (gpl_ready(gpl_key_pre(&pp->k)) && (!pp->k.prog->fs || gpl_ready(gpl_key_fs(&pp->k)))));
        // [XCDE] T240: a prewarmed pipeline (an area's / a scene's recorded variant, built on its loading screen) is
        // taken whole from the driver's cache when the precompilation put it there (precompile.c builds every recorded
        // variant's optimized pipeline): the scene starts with its final pipelines instead of fast links that a
        // low-priority job replaces after their first draw. A miss (not precompiled, another driver) links as before.
        static int precompiled = -1;
        if (precompiled < 0) { FILE *pf = fopen("cache/precompile_done.txt", "r"); precompiled = pf != NULL; if (pf) fclose(pf); }
        if ((pp->how & 0x80) && precompiled && !det_gpl) libs_ready = false;
        r = det_gpl || libs_ready ? VK_PIPELINE_COMPILE_REQUIRED
                                  : pipeline_whole(&pp->k, g_vk.pipeline_cache_control ? VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT : 0, &p);
        if (r == VK_SUCCESS) {
            atomic_fetch_add(&stat_gpl_cached, 1);
            atomic_fetch_add(&hc_cached_ns, SDL_GetTicksNS() - pp->t_b0); atomic_fetch_add(&hc_cached_n, 1);
            pp->how = (pp->how & 0x80) | 1;
        } else {
            uint64_t t_l0 = SDL_GetTicksNS();
            void *ents[4] = {0};
            r = gpl_link(&pp->k, &p, ents);
            if (r == VK_SUCCESS) {
                atomic_fetch_add(&stat_gpl_linked, 1);
                // [XCDE] T218: a prewarmed link (nothing drew it yet) gets its optimized pipeline at its first draw
                bool later = (pp->how & 0x80) != 0;
                pp->how = (pp->how & 0x80) | (later ? 0x40 : 0) | 2; pp->libs_new = tl_libs_new; pp->t_b1 = SDL_GetTicksNS();
                atomic_fetch_add(&hc_link_ns, pp->t_b1 - t_l0); atomic_fetch_add(&hc_link_n, 1);
                pp->pipe = p;
                memcpy(pp->libs, ents, sizeof pp->libs);
                atomic_fetch_add(&stat_compiles, 1);
                atomic_store(&pp->state, 1);
                if (!sync_shaders() && !later && gpl_optimize_on()) { atomic_fetch_add(&pp->jobs, 1); run_job_low(gpl_optimize, pp); }
                return;
            }
            r = pipeline_whole(&pp->k, 0, &p);  // (a piece failed: the whole pipeline as before)
            pp->how = (pp->how & 0x80) | 3;
        }
    } else {
        r = pipeline_whole(&pp->k, 0, &p);
        pp->how = (pp->how & 0x80) | 3;
    }
    pp->libs_new = tl_libs_new; pp->t_b1 = SDL_GetTicksNS();
    if ((pp->how & 3) == 3) { atomic_fetch_add(&hc_whole_ns, pp->t_b1 - pp->t_b0); atomic_fetch_add(&hc_whole_n, 1); }
    if (r != VK_SUCCESS) {
        static int n;
        if (n++ < 10) LOG("[vk] pipeline creation failed: %d\n", r);
    }
    pp->pipe = p;
    atomic_fetch_add(&stat_compiles, 1);
    atomic_store(&pp->state, r == VK_SUCCESS ? 1 : 2);
}

typedef struct { const VkGraphicsPipelineCreateInfo *pi; VkPipeline *out; VkResult r; } PwCall;
static void pw_call(void *a) {
    PwCall *c = a;
    c->r = vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, c->pi, NULL, c->out);
}
// [VEGA-FIX] what a pipeline the driver crashed on was made of (build/last_game.log)
static void pw_log_key(const PipeKey *k, int n) {
    char b[1500]; int o = 0;
    o += snprintf(b + o, sizeof b - o, "[vk] DRIVER CRASH #%d (divide by zero) in a pipeline: vs %llx fs %llx gs %d | ncolor %u color", n,
                  (unsigned long long)k->prog->code[0], (unsigned long long)k->prog->code[1], k->prog->gi != NULL, k->ncolor);
    for (uint32_t i = 0; i < k->ncolor && i < 8; i++) o += snprintf(b + o, sizeof b - o, " %d(mask %x blend %d)", (int)k->color[i], k->write_mask[i], (k->blend_on >> i) & 1);
    o += snprintf(b + o, sizeof b - o, " | depth %d stencil %d | samples %u a2c %d | topo %d fill %d logic %d | no_fs %d | attrs %x streams %x |",
                  (int)k->depth, (int)k->stencil, k->samples, k->a2c, k->topo_class, k->poly_fill, k->logic_op, k->prog->no_fs, k->attr_mask, k->used_streams);
    for (int s = 0; s < 17; s++) if (k->used_streams & (1u << s)) o += snprintf(b + o, sizeof b - o, " s%d(stride %u div %u)", s, k->stride[s], k->divisor[s]);
    o += snprintf(b + o, sizeof b - o, " | fmt");
    for (int i = 0; i < 32; i++) if (k->attr_mask & (1u << i)) o += snprintf(b + o, sizeof b - o, " a%d:%u@%u/b%u", i, k->attr_fmt[i], k->attr_off[i], k->attr_bind[i]);
    LOG("%s%c", b, 10);
}

// [FIX-TEX] XCDE_DUMP_FS_HASH=<hash>: every new pipeline drawn with that fragment shader logs its vertex layout (streams, formats, offsets)
static void attr_layout_log(const PipeKey *k, uint64_t fsh) {
    static int n;
    if (n++ >= 24) return;
    char b[1500]; int o = 0;
    o += snprintf(b + o, sizeof b - o, "[tex-fix] pipeline of fragment shader %016llx: vs %llx fs %llx | ncolor %u | attrs %x streams %x |", (unsigned long long)fsh,
                  (unsigned long long)k->prog->code[0], (unsigned long long)k->prog->code[1], k->ncolor, k->attr_mask, k->used_streams);
    for (int s = 0; s < 17; s++) if (k->used_streams & (1u << s)) o += snprintf(b + o, sizeof b - o, " s%d(stride %u div %u)", s, k->stride[s], k->divisor[s]);
    o += snprintf(b + o, sizeof b - o, " | VkFormat@offset/stream:");
    for (int i = 0; i < 32; i++) if (k->attr_mask & (1u << i)) o += snprintf(b + o, sizeof b - o, " a%d:%u@%u/b%u", i, k->attr_fmt[i], k->attr_off[i], k->attr_bind[i]);
    LOG("%s%c", b, 10);
}
static int g_mat_blue;  // [FIX-TEX] the last cb4 of the watched fragment shader had colour (0,0,1,1)
// [FIX-TEX] XCDE_BLUE_FIX=1 (or "r,g,b", 0..1): the toldo/tent material shader 69dc9c67ee198e5d draws untextured surfaces with colour = vertex colour
// x cb4[2]. Thousands of its draws read a placeholder material cb4 = (0.2,0.5,0.5,1 | 0,0,0,0 | 0,0,1,1) whose colour is pure blue; this
// replaces that cb4[2] by a neutral colour (default 0.9,0.8,0.65) in the constant-buffer copy. Other materials of the shader are untouched.
static const float *blue_fix_color(void) {
    static int init; static float c[3]; static int on;
    if (!init) {
        init = 1;
        const char *e = getenv("XCDE_BLUE_FIX");
        if (e && *e && strcmp(e, "0")) {
            c[0] = 0.9f; c[1] = 0.8f; c[2] = 0.65f;
            if (strchr(e, ',')) sscanf(e, "%f,%f,%f", &c[0], &c[1], &c[2]);
            on = 1;
        }
    }
    return on ? c : NULL;
}
static uint64_t dump_fs_want(void) {
    static int init; static uint64_t w;
    if (!init) { init = 1; const char *e = getenv("XCDE_DUMP_FS_HASH"); w = e && *e ? strtoull(e, NULL, 16) : 0; }
    return w;
}
static VkResult pipeline_whole_variant_ex(const PipeKey *k, VkPipelineCreateFlags flags, bool depth_only, bool materials,
                                          VkShaderModule fs_over, VkPipelineLayout layout_over, VkPipeline *out);
static VkResult pipeline_whole_variant(const PipeKey *k, VkPipelineCreateFlags flags,
                                       bool depth_only, bool materials, VkPipeline *out) {
    return pipeline_whole_variant_ex(k, flags, depth_only, materials, VK_NULL_HANDLE, VK_NULL_HANDLE, out);
}
// (fs_over / layout_over: another fragment stage and layout with the same vertex stage and state - T-FB-BOUNDS)
static VkResult pipeline_whole_variant_ex(const PipeKey *k, VkPipelineCreateFlags flags, bool depth_only, bool materials,
                                          VkShaderModule fs_over, VkPipelineLayout layout_over, VkPipeline *out) {
    VkPipelineShaderStageCreateInfo stages[3] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = materials ? k->prog->material_vs : k->prog->vs, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_GEOMETRY_BIT, .module = k->prog->gs, .pName = "main"}};
    uint32_t nstages = k->prog->gs ? 2 : 1;
    if (!k->raster_discard && !depth_only)
        stages[nstages++] = (VkPipelineShaderStageCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs_over ? fs_over : materials ? k->prog->material_fs : k->prog->fs, .pName = "main"};
    VkVertexInputAttributeDescription va[32];
    VkVertexInputBindingDescription vb[17];
    VkVertexInputBindingDivisorDescriptionEXT vd[17];
    uint32_t na = 0, nb = 0, nd = 0;
    for (int i = 0; i < 32; i++)
        if (k->attr_mask & (1u << i)) va[na++] = (VkVertexInputAttributeDescription){(uint32_t)i, k->attr_bind[i], k->attr_fmt[i], k->attr_off[i]};
    for (uint32_t s = 0; s < 17; s++) {
        if (!(k->used_streams & (1u << s))) continue;
        bool inst = k->divisor[s] != 0;
        vb[nb++] = (VkVertexInputBindingDescription){s, k->stride[s], inst ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
        if (inst && k->divisor[s] > 1 && g_vk.divisor) vd[nd++] = (VkVertexInputBindingDivisorDescriptionEXT){s, k->divisor[s]};
    }
    VkPipelineVertexInputDivisorStateCreateInfoEXT dvi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT,
                                                          .vertexBindingDivisorCount = nd, .pVertexBindingDivisors = vd};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, .pNext = nd ? &dvi : NULL,
                                               .vertexBindingDescriptionCount = nb, .pVertexBindingDescriptions = vb,
                                               .vertexAttributeDescriptionCount = na, .pVertexAttributeDescriptions = va};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = topo_class_base(k->topo_class)};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .rasterizerDiscardEnable = k->raster_discard,
                                                 .polygonMode = k->poly_fill ? VK_POLYGON_MODE_FILL : VK_POLYGON_MODE_LINE, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = (VkSampleCountFlagBits)k->samples, .alphaToCoverageEnable = k->a2c};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba[8] = {0};
    for (uint32_t i = 0; i < k->ncolor; i++) {
        cba[i].colorWriteMask = k->prog->no_fs ? 0 : k->write_mask[i];  // [XCDE] no fragment stage: nothing to write
        if ((k->blend_on >> i) & 1) {
            const uint8_t *b = k->blend[i];
            cba[i].blendEnable = VK_TRUE;
            cba[i].srcColorBlendFactor = blend_factor(b[1]);
            cba[i].dstColorBlendFactor = blend_factor(b[2]);
            cba[i].srcAlphaBlendFactor = blend_factor(b[3]);
            cba[i].dstAlphaBlendFactor = blend_factor(b[4]);
            cba[i].colorBlendOp = blend_op(b[5]);
            cba[i].alphaBlendOp = blend_op(b[6]);
        }
    }
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .attachmentCount = k->ncolor, .pAttachments = cba,
                                              .logicOpEnable = k->logic_op != 0, .logicOp = k->logic_op ? (VkLogicOp)(k->logic_op - 1) : VK_LOGIC_OP_COPY};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = g_vk.eds3 ? (uint32_t)NDYN_EDS3 : (uint32_t)NDYN,
                                           .pDynamicStates = g_vk.eds3 ? DYN_EDS3 : DYN};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = k->ncolor,
                                        .pColorAttachmentFormats = k->color, .depthAttachmentFormat = k->depth,
                                        .stencilAttachmentFormat = k->stencil};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = nstages,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy,
                                       .layout = layout_over ? layout_over : materials ? k->prog->material_layout : k->prog->layout, .flags = flags};
    // [VEGA-FIX] amdvlk64.dll (Vega iGPU, Windows) died here with an integer divide by zero (c0000094) in its shader
    // compiler and the whole game closed. The call is guarded: that pipeline just fails (its draws are skipped like
    // any program that failed to build) and its key is logged, to find out which state the driver chokes on.
    if (g_vk.feedback_loop) pi.flags |= VK_PIPELINE_CREATE_COLOR_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT;  // [XCDE] #7
    PwCall pc = {&pi, out, VK_ERROR_INITIALIZATION_FAILED};
    if (!plat_try_call(pw_call, &pc)) {
        static int nc;
        if (nc++ < 40) pw_log_key(k, nc);
        *out = VK_NULL_HANDLE;
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return pc.r;
}

static VkResult pipeline_whole_mode(const PipeKey *k, VkPipelineCreateFlags flags, bool depth_only, VkPipeline *out) {
    return pipeline_whole_variant(k, flags, depth_only, false, out);
}

static VkResult pipeline_whole(const PipeKey *k, VkPipelineCreateFlags flags, VkPipeline *out) {
    return pipeline_whole_mode(k, flags, false, out);
}

// ================================================================== [XCDE] T163: shader variant cache (precompilation)
// Every pipeline this executor builds is recorded in cache/variants.bin by the content of its shaders (code hashes),
// its translation keys and its render state. When the game registers a program (nvnProgramSetShaders - typically on a
// loading screen), all the variants seen with those shaders in earlier sessions are translated, compiled and turned
// into pipelines on the workers right away, so the draws that need them later find them ready instead of waiting (a
// first-time pipeline build was the main source of in-play hitches once T174 stopped dropping draws). The SPIR-V and
// Vulkan pipeline caches make each rebuild cheap; this makes it happen ahead of time. XCDE_PREWARM=0: off.
typedef struct {
    uint64_t code_hash[3];
    uint8_t has_gs, gs_in, pad[6];
    ShaderKey vkey, fkey;
    PipeKey k;  // (k.prog is NULL in the file)
} Variant;
// [review] A variant file is cache input, not a trusted program. Validate the fields that index fixed arrays before
// the record can reach pipeline_whole(): ncolor is written into cba[8] and read from write_mask[8], and the shader
// keys index translator state. The game's prewarm reads the same records, so this protects both paths.
static bool variant_valid(const Variant *v) {
    const PipeKey *k = &v->k;
    if (v->has_gs > 1 || v->gs_in > 3) return false;
    if (k->ncolor > 8 || k->a2c > 1 || k->poly_fill > 1 || k->topo_class > 2 || k->logic_op > 16) return false;
    if (k->raster_discard > 1 || (k->raster_discard && (k->ncolor || k->depth || k->stencil || k->samples != 1))) return false;
    switch (k->samples) {
    case 1: case 2: case 4: case 8: case 16: case 32: case 64: break;
    default: return false;
    }
    if (k->used_streams & ~((1u << 17) - 1)) return false;
    for (uint32_t i = 0; i < 32; i++)
        if ((k->attr_mask & (1u << i)) && k->attr_bind[i] >= 17) return false;
    for (int i = 0; i < 32; i++) if (v->vkey.attr_kind[i] > 2) return false;
    for (int i = 0; i < 8; i++) if (v->fkey.rt_kind[i] > 2) return false;
    if (v->vkey.xfb_n > 16 || v->fkey.xfb_n > 16) return false;
    for (int i = 0; i < 16; i++)
        if (v->vkey.xfb_comps[i] > 4 || v->fkey.xfb_comps[i] > 4) return false;
    if (v->vkey.alpha_func > 8 || v->fkey.alpha_func > 8) return false;
    if (v->vkey.gs_in > 3 || v->fkey.gs_in > 3) return false;
    if (v->vkey.glsl > 1 || v->fkey.glsl > 1) return false;
    return true;
}
// The on-disk record ABI shared with the offline precompiler. It validates variant files before making any jobs, so a
// record written by an incompatible build is skipped instead of becoming a pipeline failure on every run.
size_t vk_precompile_variant_size(void) { return sizeof(Variant); }
bool vk_precompile_variant_valid(const void *rec, size_t rec_size) {
    if (!rec || rec_size != sizeof(Variant)) return false;
    Variant v;
    memcpy(&v, rec, sizeof v);
    return variant_valid(&v);
}
static Variant *var_db;
static size_t var_n, var_cap;
static uint64_t var_set[1 << 18];  // hashes of the recorded variants (open addressing; [XCDE] T240: room for the whole game's tours)
static FILE *var_out;
static bool var_loaded;
static bool prewarm_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("XCDE_PREWARM"); on = (!e || atoi(e) != 0) && !sync_shaders(); }
    return on;
}
static bool var_seen(uint64_t h) {
    if (!h) h = 1;
    for (uint32_t i = (uint32_t)(h ^ (h >> 32)) & 0x3FFFF, n = 0; n < 0x40000; i = (i + 1) & 0x3FFFF, n++) {
        if (var_set[i] == h) return true;
        if (!var_set[i]) { var_set[i] = h; return false; }
    }
    return true;  // (full: stop recording)
}
// [XCDE] issue #25: the variants by their shaders' code hashes (chains in recording order). prewarm_drain scanned all
// of them (~30,000 with the seed) for every program registered - ~400 a second on the render thread after Colony 9's
// Mechon attack in the tester's log. A chain holds the variants whose (vs, fs) hashes share a bucket.
#define VAR_BUCKETS (1u << 16)
static uint32_t *var_head, *var_tail, *var_next;  // (variant index + 1; 0 = none)
static size_t var_next_cap;
static bool var_index_broken;  // (a variant could not be indexed: scan, as before)
static uint32_t var_bucket(uint64_t vs, uint64_t fs) {
    uint64_t h = vs ^ (fs * 0x9E3779B97F4A7C15ull);
    h ^= h >> 29; h *= 0xBF58476D1CE4E5B9ull; h ^= h >> 32;
    return (uint32_t)h & (VAR_BUCKETS - 1);
}
static void var_add(const Variant *v) {
    if (var_n == var_cap) { var_cap = var_cap ? var_cap * 2 : 4096; var_db = realloc(var_db, var_cap * sizeof *var_db); }
    var_db[var_n++] = *v;
    if (!var_head) { var_head = calloc(VAR_BUCKETS, sizeof *var_head); var_tail = calloc(VAR_BUCKETS, sizeof *var_tail); }
    if (var_n > var_next_cap) {
        size_t cap = var_next_cap ? var_next_cap * 2 : 4096;
        uint32_t *nx = realloc(var_next, cap * sizeof *nx);
        if (nx) { var_next = nx; var_next_cap = cap; }
    }
    if (var_index_broken || !var_head || !var_tail || var_n > var_next_cap) { var_index_broken = true; return; }  // (out of memory)
    uint32_t b = var_bucket(v->code_hash[0], v->code_hash[1]), id = (uint32_t)var_n;
    var_next[id - 1] = 0;
    if (var_tail[b]) var_next[var_tail[b] - 1] = id; else var_head[b] = id;
    var_tail[b] = id;
}
static bool var_indexed(void) { return !var_index_broken && var_head && var_tail && var_next_cap >= var_n; }
static void var_write_header(FILE *f) { uint32_t hdr[2] = {0x56435843u, (uint32_t)sizeof(Variant)}; fwrite(hdr, 4, 2, f); }
static void var_load(void) {
    if (var_loaded) return;
    var_loaded = true;
    bool ok = false;
    FILE *f = fopen("cache/variants.bin", "rb");
    if (f) {
        uint32_t hdr[2];
        if (fread(hdr, 4, 2, f) == 2 && hdr[0] == 0x56435843u && hdr[1] == (uint32_t)sizeof(Variant)) {
            ok = true;
            Variant v;
            while (fread(&v, sizeof v, 1, f) == 1)
                if (variant_valid(&v) && !var_seen(hash_words(0xcbf29ce484222325ull, &v, sizeof v))) var_add(&v);
        }
        fclose(f);
        LOG("[prewarm] %zu shader variants known (cache/variants.bin)\n", var_n);
    }
    {   // [XCDE] T211: the shipped seed (data/variants_seed.bin: variants recorded in real play, tools/research/merge_variants.py):
        // a new player's first visit to an area finds them known as if seen before (prewarmed at its loading screen)
        size_t n0 = var_n;
        FILE *sf = fopen("data/variants_seed.bin", "rb");
        uint32_t hdr[2];
        if (sf && fread(hdr, 4, 2, sf) == 2 && hdr[0] == 0x56435843u && hdr[1] == (uint32_t)sizeof(Variant)) {
            Variant v;
            while (fread(&v, sizeof v, 1, sf) == 1)
                if (variant_valid(&v) && !var_seen(hash_words(0xcbf29ce484222325ull, &v, sizeof v))) var_add(&v);
            if (!ok && var_n > n0) ok = true;  // (then written into the player's own file below)
        }
        if (sf) fclose(sf);
        if (var_n > n0) LOG("[prewarm] %zu more from the seed (data/variants_seed.bin)\n", var_n - n0);
    }
    mkdir("cache", 0755);
    if (ok) {
        // rewrite the deduplicated set (also drops a torn last record)
        var_out = fopen("cache/variants.bin", "wb");
        if (var_out) { var_write_header(var_out); fwrite(var_db, sizeof(Variant), var_n, var_out); fflush(var_out); }
    } else {
        var_out = fopen("cache/variants.bin", "wb");
        if (var_out) var_write_header(var_out);
    }
}
// a pipeline built for a draw: remember its variant
static void var_record(const NvnProgram *np, const ShaderKey *vkey, const ShaderKey *fkey, const PipeKey *k) {
    if (!prewarm_on()) return;
    var_load();
    Variant v;
    memset(&v, 0, sizeof v);
    for (int i = 0; i < 3; i++) v.code_hash[i] = np->stages[i].code_hash;
    v.has_gs = (np->stage_mask & 4) && np->stages[2].code_addr;
    v.gs_in = g_draw_gs_in;
    v.vkey = *vkey; v.fkey = *fkey;
    v.k = *k; v.k.prog = NULL;
    if (var_seen(hash_words(0xcbf29ce484222325ull, &v, sizeof v))) return;
    var_add(&v);
    if (var_out) { fwrite(&v, sizeof v, 1, var_out); fflush(var_out); }
}
// programs the game registered (game thread -> render thread)
// [XCDE] T218: the queue grows - an area registers ~1,000 programs between two draws of the black transition and
// only the first 256 were kept: the rest got no prewarm (no libraries, no recorded pipelines) and their first draws
// translated / built on the render thread (~350 programs, ~300 pipelines in the area's first frame, coldroot bench).
static NvnProgram **pw_queue;
static int pw_n, pw_cap, pw_dropped;
static pthread_mutex_t pw_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int g_reg_burst;  // [XCDE] T240: programs registered since the last present (vk_prewarm_hold)
// [XCDE] issue #25: the same shaders registered again are prewarmed again only after PW_AGAIN frames. After Colony 9's
// Mechon attack the game sets shaders ~400 times a second (tester's log: 30,000 - 48,000 per 2 min, from ~1,000): each
// one was copied (kept for the run), matched against every variant on the render thread, queued its library jobs
// again, and counted toward the registration burst that holds the next frame until the build work is done
// (vk_prewarm_hold) - the stutters that grew from then on. XCDE_PREWARM_DEDUP=0: every registration, as before.
#define PW_SEEN (1u << 16)
#define PW_AGAIN 3600  // frames (~1 min at 60 fps): pipelines evicted meanwhile are prewarmed again
static struct { uint64_t h, frame; } pw_seen[PW_SEEN];
static uint64_t pw_n_skipped;
static bool pw_recent(const NvnProgram *np) {  // (pw_lock held) prewarmed within PW_AGAIN frames: skip it
    static int on = -1;
    if (on < 0) { const char *e = getenv("XCDE_PREWARM_DEDUP"); on = !(e && *e == '0'); }
    if (!on) return false;
    bool has_gs = (np->stage_mask & 4) && np->stages[2].code_addr;
    uint64_t h = 0xcbf29ce484222325ull;
    h = (h ^ np->stages[0].code_hash) * 0x100000001B3ull;
    h = (h ^ np->stages[1].code_hash) * 0x100000001B3ull;
    h = (h ^ (np->stages[1].code_addr != 0)) * 0x100000001B3ull;
    h = (h ^ (has_gs ? np->stages[2].code_hash : 0)) * 0x100000001B3ull;
    h = (h ^ has_gs) * 0x100000001B3ull;
    h ^= h >> 33; h *= 0xff51afd7ed558ccdull; h ^= h >> 33;
    if (!h) h = 1;
    uint64_t now = renderer_present_count() + 1;  // (+1: frame 0 is a stamp, not "never")
    for (uint32_t i = (uint32_t)h & (PW_SEEN - 1), n = 0; n < 64; i = (i + 1) & (PW_SEEN - 1), n++) {
        if (pw_seen[i].h == h) {
            if (now - pw_seen[i].frame < PW_AGAIN) return true;
            pw_seen[i].frame = now;
            return false;
        }
        if (!pw_seen[i].h) { pw_seen[i].h = h; pw_seen[i].frame = now; return false; }
    }
    return false;  // (crowded: prewarm it, as before)
}
void vk_program_registered(const NvnProgram *np) {  // (objects.c set_shaders, game thread)
    if (!prewarm_on() || !(np->stage_mask & 1)) return;
    pthread_mutex_lock(&pw_lock);
    if (pw_recent(np)) {
        uint64_t k = ++pw_n_skipped;
        pthread_mutex_unlock(&pw_lock);
        if ((k & (k - 1)) == 0) LOG("[prewarm] %llu registrations of shaders prewarmed within %d frames skipped\n", (unsigned long long)k, PW_AGAIN);
        return;
    }
    pthread_mutex_unlock(&pw_lock);
    atomic_fetch_add(&g_reg_burst, 1);
    NvnProgram *c = malloc(sizeof *c);
    if (!c) return;
    *c = *np;
    c->backend = NULL;
    pthread_mutex_lock(&pw_lock);
    if (pw_n == pw_cap) {
        int cap = pw_cap ? pw_cap * 2 : 1024;
        NvnProgram **q = realloc(pw_queue, cap * sizeof *q);
        if (q) { pw_queue = q; pw_cap = cap; }
    }
    if (pw_n < pw_cap) pw_queue[pw_n++] = c; else { free(c); pw_dropped++; }
    pthread_mutex_unlock(&pw_lock);
}
#define PW_MAX 8192  // [XCDE] T218: (was 1024; ~2,600 recorded pipelines for one area are linked ahead)
static Pipe *pw_pending[PW_MAX];
static void gpl_prebuild(void *arg);
static LibJob *lv_pending[8192];  // [XCDE] T212: variant library jobs whose program isn't translated yet
static bool prebuild_libs_on(void) {  // XCDE_PREBUILD_LIBS=0/1 (default: on with pipeline libraries on a discrete GPU)
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("XCDE_PREBUILD_LIBS");
        on = g_vk.gpl && (e ? atoi(e) != 0 : g_vk.props.deviceType != VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU);
    }
    return on;
}
// pipelines whose program is ready go to the workers (render thread; also called while a draw waits)
static void prewarm_pump(void) {
    {
        int k = 0;
        for (int i = 0; i < pl_npending; i++) {
            Prog *pr = (Prog *)pl_pending[i];
            int st_ = atomic_load(&pr->state);
            if (st_ == 1) run_job(gpl_prebuild, pr);
            else if (st_ == 0) pl_pending[k++] = pr;
        }
        pl_npending = k;
        k = 0;
        for (int i = 0; i < lv_npending; i++) {  // [XCDE] T212 (before the whole pipelines: they then link)
            LibJob *j = lv_pending[i];
            int st_ = atomic_load(&j->pr->state);
            if (st_ == 1) run_job(gpl_prebuild_variant, j);
            else if (st_ == 0) lv_pending[k++] = j;
            else free(j);
        }
        lv_npending = k;
    }
    int k = 0;
    for (int i = 0; i < pw_npending; i++) {
        Pipe *pp = pw_pending[i];
        int s = atomic_load(&pp->k.prog->state);
        if (s == 1) { atomic_fetch_add(&pp->jobs, 1); run_job(build_pipeline, pp); }
        else if (s == 2) atomic_store(&pp->state, 2);
        else pw_pending[k++] = pp;
    }
    pw_npending = k;
}
static void gpl_reap(void);
static void pipe_evict(void);
static void prewarm_drain(void) {  // (render thread, start of each draw)
    gpl_reap();  // [XCDE] T188
    pipe_evict();
    if (pw_npending || pl_npending || lv_npending) prewarm_pump();
    if (!__atomic_load_n(&pw_n, __ATOMIC_RELAXED)) return;
    pthread_mutex_lock(&pw_lock);
    NvnProgram **q = pw_queue;  // (taken whole: registrations meanwhile start a new array)
    int n = pw_n;
    pw_queue = NULL; pw_n = pw_cap = 0;
    int dropped = pw_dropped; pw_dropped = 0;
    pthread_mutex_unlock(&pw_lock);
    if (dropped) LOG("[prewarm] %d registered programs dropped (out of memory)\n", dropped);
    var_load();
    uint8_t saved_gs_in = g_draw_gs_in;
    g_prewarming = true;
    for (int i = 0; i < n; i++) {
        NvnProgram *np = q[i];  // (kept: the Prog objects copy what they need from it; one small copy per registration)
        bool has_gs = (np->stage_mask & 4) && np->stages[2].code_addr;
        bool any = false;
        uint32_t lib_seen[16];  // [XCDE] T212: (program, fill mode, samples, a2c) of its variants already queued
        int nlib_seen = 0;
        // [XCDE] issue #25: only the variants of this program's bucket (all of them without the index)
        bool idx = var_indexed();
        uint32_t vid = idx ? var_head[var_bucket(np->stages[0].code_hash, np->stages[1].code_hash)] : 0;
        for (size_t v = 0; idx ? vid != 0 : v < var_n; idx ? (vid = var_next[vid - 1]) : v++) {
            Variant *vr = &var_db[idx ? vid - 1 : v];
            if (vr->code_hash[0] != np->stages[0].code_hash || vr->code_hash[1] != np->stages[1].code_hash ||
                vr->has_gs != has_gs || (has_gs && vr->code_hash[2] != np->stages[2].code_hash)) continue;
            g_draw_gs_in = vr->gs_in;
            Prog *pr = get_program(np, &vr->vkey, &vr->fkey);
            if (!pr) continue;
            any = true;
            PipeKey k = vr->k;
            k.prog = pr;
            pipe_key_canon(&k);  // [XCDE] T195 (variants recorded before it)
            if (prebuild_libs_on()) {  // [XCDE] T212: its shader libraries too, once per fill mode / samples / a2c
                uint32_t lk = (uint32_t)(uintptr_t)pr ^ ((uint32_t)k.poly_fill << 24 | (uint32_t)k.samples << 8 | k.a2c);
                bool seen = false;
                for (int t = 0; t < nlib_seen; t++) seen |= lib_seen[t] == lk;
                if (!seen && lv_npending < 8192) {
                    if (nlib_seen < 16) lib_seen[nlib_seen++] = lk;
                    LibJob *j = malloc(sizeof *j);
                    if (j) {
                        j->pr = pr; j->poly_fill = k.poly_fill; j->samples = (uint8_t)k.samples; j->a2c = k.a2c;
                        lv_pending[lv_npending++] = j;
                    }
                }
            }
            // [XCDE] T212: with its libraries prebuilt the recorded pipelines aren't built ahead whole: building them
            // whole (2-5 ms each, ~2,600 when an area registers ~1,000 programs right before its first frame) saturated
            // the workers and the first frame waited for them (0.8 - 1.3 s). XCDE_PREWARM_WHOLE=1: build them whole.
            // [XCDE] T218: they are linked ahead instead (queued after their libraries; ~0.3 ms each on the workers):
            // the area's first frame linked ~730 of them one by one on the render thread (1.2 s, coldroot fallen_arm).
            // Their optimized pipelines wait for a first draw. prelink_on: when.
            if (link_first() ? !prelink_on() || !prebuild_room() : i >= whole_batch_max()) continue;
            uint64_t ph = hash_words(0xcbf29ce484222325ull, &k, sizeof k);
            if (!ph) ph = 1;
            HEnt *pslot = htab_slot(&pipe_tab, ph);
            if (pslot->val || pw_npending == PW_MAX) continue;
            Pipe *pp = calloc(1, sizeof *pp);
            pp->k = k;
            pp->t_new = SDL_GetTicksNS();
            pp->how = 0x80;  // (prewarmed)
            pp->last_used = renderer_present_count();  // (eviction: as young as a drawn one)
            if (!pslot->key) pipe_tab.n++;
            pslot->key = ph;
            pslot->val = pp;
            pw_pending[pw_npending++] = pp;
            stat_prewarm_pipes++;
        }
        if (any) stat_prewarm_progs++;
        else if (prebuild_libs_on() && pl_npending < PL_MAX) {
            // [XCDE] T211: no variant seen yet (a new area / a new player): the variant precompilation guesses
            ShaderKey vk_ = {0}, fk_ = {0};
            vk_.glsl = fk_.glsl = 1;
            vk_.depth_minus_one = true;
            Prog *pr = get_program(np, &vk_, &fk_);
            if (pr) { pl_pending[pl_npending++] = pr; }
        }
    }
    g_draw_gs_in = saved_gs_in;
    free(q);
    g_prewarming = false;
    prewarm_pump();
}

void vk_frame_maintenance(void) {  // [XCDE] post-present per-frame maintenance (out of per-draw hot path)
    prewarm_drain();
}

// [XCDE] T240: a loading frame waits for the build work. The game registers an area's / a scene's programs on its
// loading screen or black transition, and their prewarm (libraries, prelinked pipelines, T163 / T212 / T218) ran on
// while the scene started: its first draws then waited for pipelines one by one on the render thread - and Shulk's
// head went missing for 2 frames at the start of the lab scene on a cold first viewing (9 such waits in that frame;
// none and no glitch in the runs where the prewarm had finished first). A presented frame with few draws (a loading
// screen, a black or white transition: XCDE_LOAD_HOLD_DRAWS, default 150) is held, the render thread driving the
// prewarm, until the build work is done (at most XCDE_LOAD_HOLD_MS, default 8000, per frame): the transition lasts a
// little longer and the scene starts with its pipelines ready. Gameplay frames are never held. XCDE_LOAD_HOLD_MS=0: off.
void vk_prewarm_hold(uint64_t frame_draws) {
    static int max_draws = -1, max_ms;
    if (max_draws < 0) {
        const char *e = getenv("XCDE_LOAD_HOLD_DRAWS");
        max_draws = e ? atoi(e) : 150;
        e = getenv("XCDE_LOAD_HOLD_MS");
        max_ms = e ? atoi(e) : 8000;
    }
    // a scene that starts without a loading screen (a cutscene, a new character or model set appearing) registers a
    // burst of programs between two frames: only hold cutscenes (or explicit XCDE_REG_HOLD) so field exploration /
    // movement never stalls for up to 3 s waiting on speculative background prewarm jobs.
    static int reg_min = -1, reg_ms, reg_forced;
    if (reg_min < 0) {
        const char *e = getenv("XCDE_REG_HOLD");
        reg_forced = e != NULL;
        reg_min = e ? atoi(e) : 16;
        e = getenv("XCDE_REG_HOLD_MS");
        reg_ms = e ? atoi(e) : 0;
    }
    extern bool xcde_in_cutscene(void);
    int burst = atomic_exchange(&g_reg_burst, 0);
    bool reg_hold = reg_min > 0 && burst >= reg_min && reg_ms > 0 && (reg_forced || xcde_in_cutscene());
    // [XCDE] Issue #261: only hold low-draw loading frames when 0 draws occurred or new programs were registered,
    // so menus/map/pause/dialogue frames with <=150 draws never freeze for up to 8 s on background prewarm jobs.
    bool load_hold = frame_draws <= (uint64_t)max_draws && (frame_draws == 0 || burst > 0);
    if (!max_ms || sync_shaders() || (!load_hold && !reg_hold)) return;
    int lim = !load_hold && reg_ms < max_ms ? reg_ms : max_ms;
    uint64_t t0 = SDL_GetTicksNS(), dl = t0 + (uint64_t)lim * 1000000ull;
    int n0 = -1;
    for (;;) {
        prewarm_drain();  // (programs registered meanwhile, ready translations -> their library / pipeline jobs)
        int left = __atomic_load_n(&pw_n, __ATOMIC_RELAXED) + pw_npending + pl_npending + lv_npending + atomic_load(&g_jobs_queued) +
                   atomic_load(&g_jobs_busy) + atomic_load(&g_xlat_queued);
        if (n0 < 0) n0 = left;
        if (!left || SDL_GetTicksNS() >= dl) {
            uint64_t ms = (SDL_GetTicksNS() - t0) / 1000000;
            static int nlog;
            if (n0 > 0 && nlog++ < 200)
                LOG("[prewarm] %s (%llu draws, %d programs registered) held %llu ms for %d builds%s\n",
                    frame_draws > (uint64_t)max_draws ? "scene start" : "loading frame", (unsigned long long)frame_draws, burst,
                    (unsigned long long)ms, n0, left ? " (time limit: some left)" : "");
            return;
        }
        SDL_Delay(1);
    }
}

// [XCDE] T187 (precompile.c, `xcde.exe --precompile`): one program built the way its first draw builds it -
// translate_program + compile_program (SPIR-V into cache/spirv) and its vertex / fragment pipeline libraries (gpl_pre,
// gpl_fs: they depend only on the shaders, the layout, fill mode, sample count and alpha-to-coverage) - then freed. The
// SPIR-V cache, our pipeline cache (cache/vk_pipelines.bin) and the driver's own shader cache keep the results, so the
// game's first draw with the program finds its pieces compiled: a fast link instead of native compiles. Synchronous
// (the calling thread translates and compiles). Returns 0 if not built; *vs_attr = the vertex inputs it reads.
// [XCDE] T282: a change here (or in vk_precompile_variant / the gpl_* key and state below) changes what the precompile
// warms; shader_sig.py does not hash this file (it changes for gameplay too), so bump XCDE_PRECOMPILE_ARTIFACTS_REV in
// precompile_rev.h for it instead.
int vk_precompile_program(const NvnProgram *np, const ShaderKey *vkey, const ShaderKey *fkey, uint32_t *vs_attr) {
    Prog *p = calloc(1, sizeof *p);
    p->cliff_candidate = cliff_program_known(np);
    p->fs_code_hash = np->stages[1].code_hash;
    for (int i = 0; i < 2; i++) {
        p->code[i] = np->stages[i].code_addr;
        p->src[i] = nvn_stage_code(&np->stages[i]);
        p->cmax[i] = np->stages[i].const_offset ? np->stages[i].const_offset : 0x10000;
    }
    p->vkey = *vkey;
    p->fkey = *fkey;
    p->no_fs = !(np->stage_mask & 2) || !np->stages[1].code_addr;
    tl_inline_jobs = true;
    translate_program(p);  // (and compile_program, run here)
    int ok = atomic_load(&p->state) == 1;
    if (vs_attr) *vs_attr = p->vi ? p->vi->attr_mask : 0;
    if (ok && g_vk.gpl) {
        PipeKey k;
        memset(&k, 0, sizeof k);
        k.prog = p;
        k.poly_fill = 1;
        k.samples = 1;
        VkPipeline a = VK_NULL_HANDLE, b = VK_NULL_HANDLE;
        if (gpl_pre(&k, &a) != VK_SUCCESS) ok = 0;
        if (gpl_fs(&k, &b) != VK_SUCCESS) ok = 0;
        if (a) vkDestroyPipeline(g_vk.dev, a, NULL);
        if (b) vkDestroyPipeline(g_vk.dev, b, NULL);
    }
    if (p->vs) vkDestroyShaderModule(g_vk.dev, p->vs, NULL);
    if (p->fs) vkDestroyShaderModule(g_vk.dev, p->fs, NULL);
    if (p->layout) vkDestroyPipelineLayout(g_vk.dev, p->layout, NULL);
    for (int i = 0; i < 3; i++) if (p->set_layout[i]) vkDestroyDescriptorSetLayout(g_vk.dev, p->set_layout[i], NULL);
    maxwell_free(p->vi);
    maxwell_free(p->fi);
    free(p);
    return ok;
}

// [XCDE] T240 (precompile.c): one recorded variant (cache/variants.bin / data/variants_seed.bin record, rec_size bytes)
// built the way the game ends up drawing it: its program (as vk_precompile_program) and then its whole optimized
// pipeline with the recorded render state (vertex layout, targets, blend, ...). Precompiling runs without our pipeline
// cache (g_vk.pcache null): the driver's own disk cache keeps the result, so the game's optimized build of that
// pipeline - the one that replaces its fast link a few frames after the first draw - is a cache hit. Returns 1 if built.
int vk_precompile_variant(const NvnProgram *np, const void *rec, size_t rec_size) {
    if (!vk_precompile_variant_valid(rec, rec_size)) return 0;  // (a corrupt cache record must not reach pipeline_whole)
    Variant v;
    memcpy(&v, rec, sizeof v);
    if (v.has_gs) return 0;
    Prog *p = calloc(1, sizeof *p);
    p->cliff_candidate = cliff_program_known(np);
    p->fs_code_hash = np->stages[1].code_hash;
    for (int i = 0; i < 2; i++) {
        p->code[i] = np->stages[i].code_addr;
        p->src[i] = nvn_stage_code(&np->stages[i]);
        p->cmax[i] = np->stages[i].const_offset ? np->stages[i].const_offset : 0x10000;
    }
    p->vkey = v.vkey;
    p->fkey = v.fkey;
    p->no_fs = !(np->stage_mask & 2) || !np->stages[1].code_addr;
    tl_inline_jobs = true;
    g_draw_gs_in = v.gs_in;
    translate_program(p);  // (and compile_program, run here)
    int ok = atomic_load(&p->state) == 1;
    if (ok) {
        // the recorded depth / stencil format is this machine's choice for NVN's D24S8 (textures.c depth24_stencil8):
        // D24_UNORM_S8 where the GPU has it with every feature used (NVIDIA), else D32_SFLOAT_S8 (AMD, Intel). A list
        // recorded on one maps to the other here; a D32_SFLOAT_S8 record may also be NVN's own D32S8: built both ways.
        extern VkFormat vk_depth24_stencil8(void);
        VkFormat d24 = vk_depth24_stencil8();
        PipeKey k = v.k;
        k.prog = p;
        bool both = false;
        for (int i = 0; i < 2; i++) {
            VkFormat *f = i ? &k.stencil : &k.depth;
            if (*f == VK_FORMAT_D24_UNORM_S8_UINT && d24 != VK_FORMAT_D24_UNORM_S8_UINT) *f = d24;
            else if (*f == VK_FORMAT_D32_SFLOAT_S8_UINT && d24 == VK_FORMAT_D24_UNORM_S8_UINT) both = true;
        }
        for (int pass = 0; pass < (both ? 2 : 1) && ok; pass++) {
            if (pass) {
                if (k.depth == VK_FORMAT_D32_SFLOAT_S8_UINT) k.depth = d24;
                if (k.stencil == VK_FORMAT_D32_SFLOAT_S8_UINT) k.stencil = d24;
            }
            PipeKey kc = k;
            pipe_key_canon(&kc);
            if (pass == 0 && !kc.raster_discard && g_vk.gpl && (kc.a2c != 0 || kc.samples != 1 || kc.poly_fill != 1)) {
                // [XCDE] Issue #261: vk_precompile_program only warms {poly_fill=1, samples=1, a2c=0};
                // warm non-default GPL shader libraries (e.g. a2c water/foliage/ability effects) here too.
                VkPipeline la = VK_NULL_HANDLE, lb = VK_NULL_HANDLE;
                if (kc.poly_fill != 1 && gpl_pre(&kc, &la) == VK_SUCCESS && la) vkDestroyPipeline(g_vk.dev, la, NULL);
                if ((kc.a2c != 0 || kc.samples != 1) && p->fs && gpl_fs(&kc, &lb) == VK_SUCCESS && lb) vkDestroyPipeline(g_vk.dev, lb, NULL);
            }
            VkPipeline pipe = VK_NULL_HANDLE;
            ok = pipeline_whole(&kc, 0, &pipe) == VK_SUCCESS;
            if (pipe) vkDestroyPipeline(g_vk.dev, pipe, NULL);
        }
    }
    if (p->vs) vkDestroyShaderModule(g_vk.dev, p->vs, NULL);
    if (p->fs) vkDestroyShaderModule(g_vk.dev, p->fs, NULL);
    if (p->layout) vkDestroyPipelineLayout(g_vk.dev, p->layout, NULL);
    for (int i = 0; i < 3; i++) if (p->set_layout[i]) vkDestroyDescriptorSetLayout(g_vk.dev, p->set_layout[i], NULL);
    maxwell_free(p->vi);
    maxwell_free(p->fi);
    free(p);
    return ok;
}

// ================================================================== feedback snapshots (renderer.m resolve_feedback)
static NvnTexture *feedback_tex[9];  // [XCDE] #7: up to eight colour targets plus depth
static VkImageView feedback_view[9];
static int nfeedback;
static uint64_t g_cur_fs_hash;
static NvnTexture *snap_tex[8];
static bool snap_ok[8];
static uint8_t snap_ok_mask;  // [XCDE] Wave 17: O(1) fast-exit for snapshots_invalidate
static const char *snap_why[8];
static const char *snap_reason = "?";
// [XCDE] #7: a guest texture-visibility boundary (nvnCommandBufferBarrier, a storage-image write, a host upload into a
// GPU-owned image) ends every cached same-frame feedback read. Between two boundaries the game has no guarantee that a
// draw sees its own earlier colour writes through the texture unit, so one copy per material serves until the next one.
static uint64_t feedback_visibility = 1;
void vk_feedback_write_boundary(void) {
    feedback_visibility++;
    feedback_untracked_writes++;
}
static inline void snapshots_invalidate_entries(NvnTexture *t) {
    uint8_t m = snap_ok_mask;
    if (__builtin_expect(!m, 1)) return;
    while (m) {
        int i = __builtin_ctz(m);
        m &= (uint8_t)(m - 1u);
        if (!t || snap_tex[i] == t) {
            snap_ok[i] = false;
            snap_ok_mask &= (uint8_t)~(1u << i);
            snap_why[i] = snap_reason;
        }
    }
}

static inline void snapshots_invalidate(NvnTexture *t) {
    if (!t) vk_feedback_write_boundary();
    snapshots_invalidate_entries(t);
}

typedef struct {
    NvnTexture *key; TexBackend copy;
    uint64_t visibility, frame;  // [XCDE] #7: stamps of the copy's contents (feedback_visibility, present count)
    VkImage source_image;        // the attachment image it was copied from (a resize/reallocation is a new image)
    VkRect2D dirty;
    uint64_t tracked_writes;
    uint32_t view_gen;
    VkImageView view;            // identity 2D view of copy, valid while view_gen == vk_view_gen
    bool region_only;            // [XCDE] T-FB-BOUNDS: only the drawing's screen bounds were copied (no reuse by others)
    bool storage;                // [XCDE] T-FB-BOUNDS: created with storage usage (a compute copy can write it)
} Snap;
static Snap snaps[32];
static int nsnaps;

static void feedback_forget_image(VkImage image) {
    if (!image) return;
    for (int i = 0; i < nsnaps; i++)
        if (snaps[i].source_image == image) snaps[i].tracked_writes = 0;
}

static void snapshots_invalidate_target(NvnTexture *t) {
    feedback_visibility++;
    if (fb_regions && t && t->backend) feedback_forget_image(((TexBackend *)t->backend)->image);
    snapshots_invalidate_entries(NULL);
}

static void feedback_track_draw(const Prog *pr, const PipeKey *key) {
    if (st.raster_discard || !ss.sc.extent.width || !ss.sc.extent.height) return;
    VkRect2D draw = ss.sc;
    if (ss.poly_mode == VK_POLYGON_MODE_FILL &&
        (ss.topo == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST || ss.topo == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP)) {
        // Filled triangles are clipped in NDC before the viewport transform.
        float far_x = ss.vp.x + ss.vp.width, far_y = ss.vp.y + ss.vp.height;
        float x0 = fmaxf(draw.offset.x, floorf(fminf(ss.vp.x, far_x)) - 1);
        float y0 = fmaxf(draw.offset.y, floorf(fminf(ss.vp.y, far_y)) - 1);
        float x1 = fminf(draw.offset.x + draw.extent.width, ceilf(fmaxf(ss.vp.x, far_x)) + 1);
        float y1 = fminf(draw.offset.y + draw.extent.height, ceilf(fmaxf(ss.vp.y, far_y)) + 1);
        if (x1 <= x0 || y1 <= y0) return;
        draw = (VkRect2D){{(int32_t)x0, (int32_t)y0}, {(uint32_t)(x1 - x0), (uint32_t)(y1 - y0)}};
    }
    for (uint32_t i = 0; i < pass_ncolor && i < (uint32_t)st.rt.ncolor; i++) {
        NvnTexture *target = st.rt.color[i];
        if (!target || !target->backend || pass_color[i] == VK_FORMAT_UNDEFINED || pr->no_fs) continue;
        uint32_t writes = g_vk.eds3 ? (st.channel_mask >> (4 * i)) & 15 : key->write_mask[i];
        if (!writes || !((pr->fi->out_mask >> (4 * i)) & 15)) continue;
        VkImage image = ((TexBackend *)target->backend)->image;
        for (int j = 0; j < nsnaps; j++) {
            Snap *s = &snaps[j];
            if (s->source_image != image || s->tracked_writes != feedback_untracked_writes) continue;
            if (!s->dirty.extent.width) { s->dirty = draw; continue; }
            int32_t x = s->dirty.offset.x < draw.offset.x ? s->dirty.offset.x : draw.offset.x;
            int32_t y = s->dirty.offset.y < draw.offset.y ? s->dirty.offset.y : draw.offset.y;
            uint32_t right = (uint32_t)s->dirty.offset.x + s->dirty.extent.width;
            uint32_t bottom = (uint32_t)s->dirty.offset.y + s->dirty.extent.height;
            uint32_t draw_right = (uint32_t)draw.offset.x + draw.extent.width;
            uint32_t draw_bottom = (uint32_t)draw.offset.y + draw.extent.height;
            s->dirty = (VkRect2D){{x, y}, {(right > draw_right ? right : draw_right) - (uint32_t)x,
                                          (bottom > draw_bottom ? bottom : draw_bottom) - (uint32_t)y}};
        }
    }
}

static TmpCamera tmp_cam;            // this frame's (ok = found)
static NvnTexture *tmp_depth_tex;    // kept across frames for prepass jitter
static uint64_t tmp_cam_frame = ~0ull;

// [XCDE] issue #25: a freed texture's address can be reused by a new one; without this the
// snapshot caches still match it by pointer and a stale snapshot is bound (textures that
// "jump", broken models after long sessions).
void vk_texture_gone(NvnTexture *t) {
    // The texture object dies even if another alias still owns its backing image.
    if (tmp_depth_tex == t) {
        tmp_depth_tex = NULL;
        tmp_cam.ok = false;
        tmp_cam_frame = ~0ull;
    }
    snapshots_invalidate(t);
    for (int k = 0; k < 8; k++) if (snap_tex[k] == t) { snap_tex[k] = NULL; snap_ok[k] = false; snap_ok_mask &= (uint8_t)~(1u << k); }
    for (int k = 0; k < nsnaps; k++) if (snaps[k].key == t) snaps[k].key = NULL;  // (image is reused, key is not)
}

static inline NvnTexture *shader_texture_object(int stage, ShaderTexture *st_) {
    int slot = ((int)st_->handle_offset - 0x20) / 8;
    uint64_t h = (slot >= 0 && slot < 32) ? st.tex[stage][slot] : 0;
    if (__builtin_expect(st_->is_image, 0)) { int k = ((int)st_->handle_offset - 0x120) / 8; h = (k >= 0 && k < 8) ? st.img[stage][k] : 0; }  // [XCDE]
    uint32_t tic = h & 0xFFFFF;
    if (!h || !st.tpool || tic >= (uint32_t)st.tpool->count) return NULL;
    return ((NvnTexEntry *)st.tpool->entries)[tic].tex;
}

static inline bool is_attachment(NvnTexture *t) {
    if (!t) return false;
    if (t == st.rt.depth) return true;
    for (int i = 0; i < st.rt.ncolor; i++) if (t == st.rt.color[i]) return true;
    return false;
}

// Default to half resolution only for audited projected color feedback.
// Other materials may depend on their source dimensions or filtering footprint.
static VkExtent2D snapshot_extent(const TexBackend *src, bool projected_feedback) {
    VkExtent2D full = {src->width, src->height};
    static int mode = -2;
    if (mode == -2) {
        const char *e = getenv("XCDE_FB_HALF_RES");
        mode = e ? strcmp(e, "1") == 0 : -1;
    }
    bool enabled = mode < 0 ? projected_feedback : mode != 0;
    // Note: resolve_feedback only snapshots sampled (non-is_image, !storage_bound) reads, so a source texture
    // that gained STORAGE_BIT from an unrelated SULD/SUST pass (T192) can still take a half-res sampled snapshot.
    if (!enabled || src->aspect != VK_IMAGE_ASPECT_COLOR_BIT || src->layers != 1 ||
        src->depth != 1 || src->levels != 1 || src->samples != 1 || src->width < 3840 || src->height < 2160)
        return full;
    static int rgba8 = -1, rgb10 = -1;
    int *supported;
    if (src->format == VK_FORMAT_R8G8B8A8_UNORM) supported = &rgba8;
    else if (src->format == VK_FORMAT_A2B10G10R10_UNORM_PACK32) supported = &rgb10;
    else return full;
    if (*supported < 0) {
        VkFormatProperties properties;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, src->format, &properties);
        VkFormatFeatureFlags required = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT |
                                        VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        *supported = (properties.optimalTilingFeatures & required) == required;
    }
    if (!*supported) return full;
    return (VkExtent2D){(src->width + 1) / 2, (src->height + 1) / 2};
}

// [XCDE] T-FB-BOUNDS switch (see the section after snapshot_view)
static int fbb_mode = -1;
static bool fbb_on(void) {
    if (fbb_mode < 0) {
        const char *e = getenv("XCDE_FB_BOUNDS");
        VkPhysicalDeviceFeatures pf;
        vkGetPhysicalDeviceFeatures(g_vk.phys, &pf);  // (device.c enables both whenever the GPU has them)
        fbb_mode = (!e || atoi(e) != 0) && pf.shaderStorageImageWriteWithoutFormat && pf.fragmentStoresAndAtomics;
    }
    return fbb_mode;
}
static bool fbb_storage_format(VkFormat fmt) {
    switch (fmt) {
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
    case VK_FORMAT_R16G16B16A16_SFLOAT:
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
    case VK_FORMAT_R16G16_SFLOAT:
    case VK_FORMAT_R16_SFLOAT:
    case VK_FORMAT_R32G32B32A32_SFLOAT:
    case VK_FORMAT_R32G32_SFLOAT:
    case VK_FORMAT_R32_SFLOAT:
    case VK_FORMAT_R8G8_UNORM:
    case VK_FORMAT_R8_UNORM:
    case VK_FORMAT_R16G16B16A16_UNORM:
    case VK_FORMAT_R16G16_UNORM:
    case VK_FORMAT_R16_UNORM:
    case VK_FORMAT_R8G8B8A8_SNORM:
    case VK_FORMAT_R8G8_SNORM:
    case VK_FORMAT_R8_SNORM:
        return true;
    default:
        return false;
    }
}
static TexBackend *snapshot_image(NvnTexture *t, TexBackend *src, VkExtent2D extent) {
    // [XCDE] Perf: key snapshots by (texture, extent, format, samples) so full-res and half-res snapshots of the
    // same render target coexist without destroying/recreating VkImages and bumping vk_view_gen every frame.
    Snap *s = NULL, *free_exact = NULL, *free_any = NULL;
    for (int i = 0; i < nsnaps; i++) {
        Snap *c = &snaps[i];
        bool match = c->copy.image && c->copy.width == extent.width && c->copy.height == extent.height &&
                     c->copy.format == src->format && c->copy.samples == src->samples;
        if (c->key == t && match) { s = c; break; }
        if (!c->key) {
            if (match && !free_exact) free_exact = c;
            else if (!free_any) free_any = c;
        }
    }
    if (!s) {
        if (free_exact) s = free_exact;
        else if (nsnaps < 32) s = &snaps[nsnaps++];
        else if (free_any) s = free_any;
        else { static int rr; s = &snaps[rr++ & 31]; }
        s->key = t;
        s->tracked_writes = 0;
    }
    TexBackend *d = &s->copy;
    if (d->image && (d->width != extent.width || d->height != extent.height || d->format != src->format || d->samples != src->samples)) {
        vk_views_forget(d);  // (resolution change)
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
    }
    if (!d->image) {
        s->view = VK_NULL_HANDLE;
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = src->format,
                                .extent = {extent.width, extent.height, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = (VkSampleCountFlagBits)src->samples, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        s->storage = false;
        if (fbb_on() && src->samples == 1 && src->aspect == VK_IMAGE_ASPECT_COLOR_BIT &&
            fbb_storage_format(src->format)) {
            VkImageFormatProperties props;
            if (vkGetPhysicalDeviceImageFormatProperties(g_vk.phys, ci.format, ci.imageType, ci.tiling,
                    ci.usage | VK_IMAGE_USAGE_STORAGE_BIT, ci.flags, &props) == VK_SUCCESS) {
                ci.usage |= VK_IMAGE_USAGE_STORAGE_BIT;  // (T-FB-BOUNDS: the bounded compute copy writes it)
                s->storage = true;
            }
        }
        // RADV copies these large G-buffer formats faster into images created
        // with color-attachment usage. The snapshot still uses the exact transfer
        // copy, with the same contents and visibility scope for cliff batching.
        static int render_target_usage = -1;
        if (render_target_usage < 0) {
            const char *e = getenv("XCDE_FB_COLOR_ATTACHMENT");
            render_target_usage = (!e || atoi(e) != 0) &&
                g_vk.driver_props.driverID == VK_DRIVER_ID_MESA_RADV &&
                g_vk.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
        }
        VkResult result = VK_ERROR_FORMAT_NOT_SUPPORTED;
        if (render_target_usage && src->samples == 1 && src->width >= 1920 && src->height >= 1080 &&
            (src->format == VK_FORMAT_R8G8B8A8_UNORM || src->format == VK_FORMAT_A2B10G10R10_UNORM_PACK32)) {
            VkImageUsageFlags original_usage = ci.usage;
            ci.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
            VkImageFormatProperties props;
            if (vkGetPhysicalDeviceImageFormatProperties(g_vk.phys, ci.format, ci.imageType, ci.tiling,
                                                         ci.usage, ci.flags, &props) == VK_SUCCESS &&
                ci.extent.width <= props.maxExtent.width && ci.extent.height <= props.maxExtent.height &&
                (props.sampleCounts & ci.samples)) {
                result = vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL);
            }
            ci.usage = original_usage;
        }
        if (result != VK_SUCCESS)
            VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
        d->format = src->format; d->width = extent.width; d->height = extent.height; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = src->samples; d->aspect = src->aspect; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        // Starts in UNDEFINED; resolve_feedback transitions UNDEFINED -> TRANSFER_DST_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL.
    }
    return d;
}

// [XCDE] #7: copies always use one identity 2D view; keep it with the copy instead of a view-cache lookup per draw.
static VkImageView snapshot_view(Snap *s) {
    extern uint32_t vk_view_gen;
    if (!s->view || s->view_gen != vk_view_gen) {
        static const VkComponentMapping id = {0};
        VkImageAspectFlags a = s->copy.aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : s->copy.aspect;
        s->view = vk_image_view(&s->copy, VK_IMAGE_VIEW_TYPE_2D, s->copy.format, 0, 1, 0, 1, id, a);
        s->view_gen = vk_view_gen;
    }
    return s->view;
}

// ================================================================== [XCDE] T-FB-BOUNDS
// The projected character materials (Prog.projected_feedback) read their feedback snapshots only at the fragment's own
// projected screen position (MATERIAL: t4/t6/t7/t8 at clip v5.xy / v5.w * (0.5, -0.5) + 0.5, the pixel itself), so a
// copy of the whole 4K target (two batches a frame in Banquet Hall, 0.25 + 0.11 ms) serves a draw that covers a small
// part of the screen. The copy is bounded on the GPU instead (XCDE_FB_BOUNDS=0: whole copies as before):
//  1. the reader draw runs once more inside its pass with a fragment stage that records the bounding box of its
//     rasterized fragments (subgroup min / max, one atomic per subgroup) and discards (no colour / depth / stencil write);
//  2. the pass ends; a one-thread dispatch turns the box (plus FB_MARGIN pixels for the filter footprint, even-aligned)
//     into indirect dispatch sizes; one compute copy per snapshot writes only that box (half-resolution: the same 2x2
//     average as the linear blit);
//  3. the draw is recorded again (fbb_replay): it binds the now-copied snapshots and draws as before.
// A bounded snapshot serves only that draw (Snap.region_only): later reads, the fast draw path, MDI and cliff batches
// copy again or stay per draw. So a program whose draws mostly share one whole copy per visibility epoch (Banquet Hall:
// ~60 draws of fs 72d95ba300 read one copy) keeps the whole copy (Prog.fbb_shared / fbb_copies); bounding each of
// those draws cost a pass break apiece, 173 -> 148 fps. Banquet Hall, user ini, 4K, two runs each: 174.0 / 173.1 ->
// 176.7 / 177.9 fps, GPU 5.25 -> 5.15 ms/f (two 0.25 + 0.11 ms whole copies become ~0.01 ms bounded ones).
#define FBB_SLOT 256u     // (bytes per box: minStorageBufferOffsetAlignment is at most 256)
#define FBB_SLOTS 256u
#define FB_MARGIN 8u
struct FbbPend { NvnTexture *t; TexBackend *src, *dst; Snap *snap; int si; VkPipelineStageFlags2 dst_stages; };
static struct FbbPend fbb_pend[9];
static int fbb_np;
static bool fbb_replay, fbb_region_bound;
static uint64_t fbb_stat_draws, fbb_stat_copies, fbb_stat_fallback;
static VkDescriptorSetLayout fbb_fs_set, fbb_cs_set;
static VkPipelineLayout fbb_cs_layout;
static VkPipeline fbb_prep_pipe, fbb_copy_pipe;
static VkShaderModule fbb_fs_module;
static VkSampler fbb_linear;
static struct { VkBuffer buf; VmaAllocation mem; uint64_t seq; uint32_t used; } fbb_arena[SUBS];

static const char fbb_fs_glsl[] =
    "#version 450\n"
    "#extension GL_KHR_shader_subgroup_basic : require\n"
    "#extension GL_KHR_shader_subgroup_arithmetic : require\n"
    "layout(set = 1, binding = 0, std430) buffer B { uint b[]; };\n"
    "void main() {\n"
    "    uvec2 p = uvec2(max(gl_FragCoord.xy, vec2(0.0)));\n"
    "    uvec2 lo = subgroupMin(p), hi = subgroupMax(p);\n"
    "    if (subgroupElect()) {\n"
    "        atomicMin(b[0], lo.x); atomicMin(b[1], lo.y); atomicMax(b[2], hi.x); atomicMax(b[3], hi.y);\n"
    "    }\n"
    "    discard;\n"
    "}\n";
// box words: 0..3 min x, min y, max x, max y (pixels); 4..7 the copy box x0, y0, x1, y1 (even); 8..10 full-resolution
// dispatch, 11..13 half-resolution dispatch (8x8 groups)
static const char fbb_prep_glsl[] =
    "#version 450\n"
    "layout(local_size_x = 1) in;\n"
    "layout(set = 0, binding = 0, std430) buffer B { uint b[]; };\n"
    "layout(push_constant) uniform P { uint w, h, margin; } pc;\n"
    "void main() {\n"
    "    uint x0 = 0u, y0 = 0u, x1 = 0u, y1 = 0u;\n"
    "    if (b[2] >= b[0] && b[3] >= b[1]) {\n"
    "        x0 = (b[0] > pc.margin ? b[0] - pc.margin : 0u) & ~1u;\n"
    "        y0 = (b[1] > pc.margin ? b[1] - pc.margin : 0u) & ~1u;\n"
    "        x1 = min((min(b[2] + 1u + pc.margin, pc.w) + 1u) & ~1u, pc.w);\n"
    "        y1 = min((min(b[3] + 1u + pc.margin, pc.h) + 1u) & ~1u, pc.h);\n"
    "        if (x1 <= x0 || y1 <= y0) { x0 = y0 = x1 = y1 = 0u; }\n"
    "    }\n"
    "    b[4] = x0; b[5] = y0; b[6] = x1; b[7] = y1;\n"
    "    uint wx = x1 - x0, wy = y1 - y0;\n"
    "    b[8] = (wx + 7u) / 8u; b[9] = (wy + 7u) / 8u; b[10] = 1u;\n"
    "    b[11] = (wx / 2u + 7u) / 8u; b[12] = (wy / 2u + 7u) / 8u; b[13] = 1u;\n"
    "}\n";
static const char fbb_copy_glsl[] =
    "#version 450\n"
    "layout(local_size_x = 8, local_size_y = 8) in;\n"
    "layout(set = 0, binding = 0, std430) readonly buffer B { uint b[]; };\n"
    "layout(set = 0, binding = 1) uniform sampler2D src;\n"
    "layout(set = 0, binding = 2) uniform writeonly image2D dst;\n"
    "layout(push_constant) uniform P { uint w, h, margin, half_; } pc;\n"
    "void main() {\n"
    "    uvec2 g = gl_GlobalInvocationID.xy;\n"
    "    if (pc.half_ != 0u) {\n"
    "        uvec2 q = uvec2(b[4], b[5]) / 2u + g;\n"
    "        if (q.x * 2u >= b[6] || q.y * 2u >= b[7]) return;\n"
    "        vec2 uv = (vec2(q) * 2.0 + 1.0) / vec2(float(pc.w), float(pc.h));\n"
    "        imageStore(dst, ivec2(q), textureLod(src, uv, 0.0));\n"
    "    } else {\n"
    "        uvec2 p = uvec2(b[4], b[5]) + g;\n"
    "        if (p.x >= b[6] || p.y >= b[7]) return;\n"
    "        imageStore(dst, ivec2(p), texelFetch(src, ivec2(p), 0));\n"
    "    }\n"
    "}\n";

static VkPipeline fbb_compute(const char *src, const char *name) {
    size_t words;
    uint32_t *code = vk_glsl_to_spirv(src, STAGE_COMPUTE, name, &words);
    if (!code) return VK_NULL_HANDLE;
    VkShaderModule m = vk_module(code, words);
    free(code);
    if (!m) return VK_NULL_HANDLE;
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                  .module = m, .pName = "main"}, .layout = fbb_cs_layout};
    VkPipeline p = VK_NULL_HANDLE;
    if (vkCreateComputePipelines(g_vk.dev, g_vk.pcache, 1, &ci, NULL, &p) != VK_SUCCESS) p = VK_NULL_HANDLE;
    vkDestroyShaderModule(g_vk.dev, m, NULL);
    return p;
}
static bool fbb_init(void) {
    static int ok = -1;
    if (ok >= 0) return ok;
    ok = 0;
    VkDescriptorSetLayoutBinding fb = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &fb};
    VkDescriptorSetLayoutBinding cb[3] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
                                          {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
                                          {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
    VkDescriptorSetLayoutCreateInfo cci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = cb};
    if (vkCreateDescriptorSetLayout(g_vk.dev, &fci, NULL, &fbb_fs_set) != VK_SUCCESS ||
        vkCreateDescriptorSetLayout(g_vk.dev, &cci, NULL, &fbb_cs_set) != VK_SUCCESS) goto fail;
    VkPushConstantRange push = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
    VkPipelineLayoutCreateInfo lci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                      .pSetLayouts = &fbb_cs_set, .pushConstantRangeCount = 1, .pPushConstantRanges = &push};
    if (vkCreatePipelineLayout(g_vk.dev, &lci, NULL, &fbb_cs_layout) != VK_SUCCESS) goto fail;
    fbb_prep_pipe = fbb_compute(fbb_prep_glsl, "feedback bounds prep");
    fbb_copy_pipe = fbb_compute(fbb_copy_glsl, "feedback bounds copy");
    size_t words;
    uint32_t *code = vk_glsl_to_spirv(fbb_fs_glsl, STAGE_FRAGMENT, "feedback bounds fs", &words);
    if (code) { fbb_fs_module = vk_module(code, words); free(code); }
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR,
        .minFilter = VK_FILTER_LINEAR, .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = 0};
    if (vkCreateSampler(g_vk.dev, &si, NULL, &fbb_linear) != VK_SUCCESS) fbb_linear = VK_NULL_HANDLE;
    if (!fbb_prep_pipe || !fbb_copy_pipe || !fbb_fs_module || !fbb_linear) goto fail;
    ok = 1;
    LOG("[vk] feedback bounds (T-FB-BOUNDS): on\n");
    return true;
fail:
    LOG("[vk] feedback bounds (T-FB-BOUNDS): setup failed, whole copies as before\n");
    return false;
}
// a zeroed-for-min/max box for this submission (initialised in its upload buffer, which runs first)
static bool fbb_slot(VkBuffer *buf, VkDeviceSize *off) {
    typeof(fbb_arena[0]) *a = &fbb_arena[cur_sub];
    uint64_t seq = vk_pending_seq();
    if (a->seq != seq) { a->used = 0; a->seq = seq; }
    if (a->used == FBB_SLOTS) return false;
    if (!a->buf) {
        VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = FBB_SLOT * FBB_SLOTS,
            .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateBuffer(g_vk.vma, &info, &ai, &a->buf, &a->mem, NULL) != VK_SUCCESS) { a->buf = VK_NULL_HANDLE; return false; }
    }
    *buf = a->buf;
    *off = (VkDeviceSize)a->used++ * FBB_SLOT;
    VkCommandBuffer up = vk_upload_cmd();
    vkCmdFillBuffer(up, *buf, *off, 8, 0xFFFFFFFFu);
    vkCmdFillBuffer(up, *buf, *off + 8, FBB_SLOT - 8, 0);
    return true;
}
// resolve_feedback: may these copies be bounded? (all colour, own-pixel projected reads, same even extent, storage)
static bool fbb_eligible(const Prog *pr) {
    if (!fbb_on() || fbb_replay || g_debug_frame || (!pr->projected_feedback && !pr->own_pixel_feedback_mask) || pr->gi) return false;
    // (a bounded snapshot serves one draw: a program whose draws mostly share one whole copy per epoch keeps it)
    return pr->fbb_shared * 2 <= pr->fbb_copies;
}
// draw_: the bounds draw and the bounded copies, just before the reader's own draw call (in its pass, its state bound).
// false: nothing recorded - the caller makes the snapshots whole again (fbb_fallback).
static bool copy_barrier_full(void);
static bool fbb_record(Pipe *pp, Prog *pr, VkCommandBuffer cb, bool use_index, uint32_t count, uint32_t inst,
                       uint32_t first, uint32_t base_inst, uint32_t icount, int32_t base_vertex) {
    if (!in_pass || !fbb_init()) return false;
    uint32_t w = fbb_pend[0].src->width, h = fbb_pend[0].src->height;
    for (int k = 0; k < fbb_np; k++) {
        struct FbbPend *e = &fbb_pend[k];
        if (e->src->width != w || e->src->height != h || !e->snap || !e->snap->storage) return false;
    }
    if ((w | h) & 1) return false;
    if (!pr->bounds_layout) {
        VkDescriptorSetLayout sl[2] = {pr->set_layout[0], fbb_fs_set};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 2, .pSetLayouts = sl};
        if (vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &pr->bounds_layout) != VK_SUCCESS) { pr->bounds_layout = VK_NULL_HANDLE; return false; }
    }
    if (!pp->bounds_tried) {
        pp->bounds_tried = true;
        if (pipeline_whole_variant_ex(&pp->k, 0, false, false, fbb_fs_module, pr->bounds_layout, &pp->bounds_pipe) != VK_SUCCESS)
            pp->bounds_pipe = VK_NULL_HANDLE;
    }
    if (!pp->bounds_pipe) return false;
    VkBuffer buf;
    VkDeviceSize off;
    if (!fbb_slot(&buf, &off)) return false;
    // 1. bounds draw (the reader's pass and state; only the fragment stage and its set differ)
    if (g_gpuprof_frame) gp_mark(cb, "feedback bounds draw");
    VkDescriptorSet fs = vk_alloc_set(fbb_fs_set);
    VkDescriptorBufferInfo bi = {buf, off, FBB_SLOT};
    VkWriteDescriptorSet wr = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = fs, .dstBinding = 0, .descriptorCount = 1,
                               .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi};
    vkUpdateDescriptorSets(g_vk.dev, 1, &wr, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pp->bounds_pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->bounds_layout, 1, 1, &fs, 0, NULL);
    if (!use_index) vkCmdDraw(cb, count, inst, first, base_inst);
    else vkCmdDrawIndexed(cb, icount, inst, 0, base_vertex, base_inst);
    bool was_untracked = !in_pass && pass_untracked;
    vk_end_pass();
    cb = vk_cmd();
    // 2. box -> dispatch sizes; then the bounded copies
    VkImageMemoryBarrier2 imb[18];
    int ni = 0;
    bool optimal = vk_optimal_layouts_on();
    bool all_src_ro = optimal;
    for (int k = 0; k < fbb_np; k++) {
        struct FbbPend *e = &fbb_pend[k];
        if (e->src->has_storage) all_src_ro = false;
        bool seen = false;
        for (int j = 0; j < k; j++) seen |= fbb_pend[j].src == e->src;
        if (!seen) {
            VkImageLayout old = e->src->cur_layout ? e->src->cur_layout : VK_IMAGE_LAYOUT_GENERAL;
            VkImageLayout nl = optimal && !e->src->has_storage ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
            imb[ni++] = (VkImageMemoryBarrier2){.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT |
                                (e->src->has_storage ? VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT : 0),
                .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT |
                                 (e->src->has_storage ? VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT : 0),
                .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, .dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                .oldLayout = old, .newLayout = nl, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = e->src->image,
                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
            e->src->cur_layout = nl;
        }
        imb[ni++] = (VkImageMemoryBarrier2){.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                            VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, .dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = e->dst->image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    }
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                           .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                           .dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb,
                           .imageMemoryBarrierCount = (uint32_t)ni, .pImageMemoryBarriers = imb};
    vkCmdPipelineBarrier2(cb, &di);
    if (g_gpuprof_frame) gp_mark(cb, "feedback bounded copies (%d)", fbb_np);
    uint32_t pc[4] = {w, h, FB_MARGIN, 0};
    VkDescriptorSet ps = vk_alloc_set(fbb_cs_set);
    VkWriteDescriptorSet pw = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ps, .dstBinding = 0, .descriptorCount = 1,
                               .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi};
    vkUpdateDescriptorSets(g_vk.dev, 1, &pw, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, fbb_prep_pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, fbb_cs_layout, 0, 1, &ps, 0, NULL);
    vkCmdPushConstants(cb, fbb_cs_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, pc);
    vkCmdDispatch(cb, 1, 1, 1);
    VkMemoryBarrier2 mb2 = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                            .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                            .dstStageMask = VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                            .dstAccessMask = VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT};
    VkDependencyInfo di2 = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb2};
    vkCmdPipelineBarrier2(cb, &di2);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, fbb_copy_pipe);
    static const VkComponentMapping id = {0};
    for (int k = 0; k < fbb_np; k++) {
        struct FbbPend *e = &fbb_pend[k];
        bool half = e->dst->width != e->src->width;
        VkDescriptorSet cs = vk_alloc_set(fbb_cs_set);
        VkDescriptorImageInfo si = {fbb_linear, vk_image_view(e->src, VK_IMAGE_VIEW_TYPE_2D, e->src->format, 0, 1, 0, 1, id,
                                                              VK_IMAGE_ASPECT_COLOR_BIT), e->src->cur_layout};
        VkDescriptorImageInfo di_ = {VK_NULL_HANDLE, snapshot_view(e->snap), VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet ws[3] = {
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = cs, .dstBinding = 0, .descriptorCount = 1,
             .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = cs, .dstBinding = 1, .descriptorCount = 1,
             .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &si},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = cs, .dstBinding = 2, .descriptorCount = 1,
             .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &di_}};
        vkUpdateDescriptorSets(g_vk.dev, 3, ws, 0, NULL);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, fbb_cs_layout, 0, 1, &cs, 0, NULL);
        pc[3] = half;
        vkCmdPushConstants(cb, fbb_cs_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, pc);
        vkCmdDispatchIndirect(cb, buf, off + (half ? 44 : 32));
        fbb_stat_copies++;
    }
    ni = 0;
    for (int k = 0; k < fbb_np; k++) {
        struct FbbPend *e = &fbb_pend[k];
        imb[ni++] = (VkImageMemoryBarrier2){.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            .dstStageMask = e->dst_stages ? e->dst_stages : VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            .dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_GENERAL, .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = e->dst->image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    }
    VkMemoryBarrier2 war = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT};
    VkDependencyInfo di3 = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = all_src_ro ? 0u : 1u,
        .pMemoryBarriers = all_src_ro ? NULL : &war,
        .imageMemoryBarrierCount = (uint32_t)ni, .pImageMemoryBarriers = imb};
    vkCmdPipelineBarrier2(cb, &di3);
    // [XCDE] Perf: di3 orders compute writes -> fragment reads on e->dst, and either begin_pass()'s
    // SHADER_READ_ONLY_OPTIMAL -> COLOR_ATTACHMENT_OPTIMAL transition (all_src_ro) or war above orders
    // compute reads -> color/storage writes on e->src.
    if (!was_untracked && !copy_barrier_full()) pass_untracked = false;
    fbb_stat_draws++;
    if ((fbb_stat_draws & 1023) == 0)
        LOG("[fbbounds] %llu bounded draws, %llu bounded copies, %llu fell back to whole copies\n",
            (unsigned long long)fbb_stat_draws, (unsigned long long)fbb_stat_copies, (unsigned long long)fbb_stat_fallback);
    return true;
}
// the bounded path could not run: the snapshots are not valid (the replay copies them whole)
static void fbb_fallback(void) {
    for (int k = 0; k < fbb_np; k++) {
        Snap *s = fbb_pend[k].snap;
        if (s) { s->visibility = 0; s->frame = 0; s->region_only = false; }
        snap_ok[fbb_pend[k].si] = false;
        snap_ok_mask &= (uint8_t)~(1u << fbb_pend[k].si);
    }
    fbb_stat_fallback++;
}

// (debug frames) a depth image's depth values as a greyscale PGM, stretched over its own min..max
static void debug_save_depth(TexBackend *b, const char *path) {
    if (!b || !b->image || !(b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) || b->format != VK_FORMAT_D32_SFLOAT_S8_UINT) return;
    uint64_t n = (uint64_t)b->width * b->height;
    VkSpan out = vk_readback(n * 4);
    VkCommandBuffer cb = vk_cmd();
    vk_tex_transition(cb, b, VK_IMAGE_LAYOUT_GENERAL);
    vk_full_barrier(cb);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1},
                           .imageExtent = {b->width, b->height, 1}};
    vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    const float *d = out.ptr;
    float lo = 1e30f, hi = -1e30f;
    for (uint64_t i = 0; i < n; i++) { if (d[i] < lo) lo = d[i]; if (d[i] > hi) hi = d[i]; }
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P5 %u %u 255\n", b->width, b->height);
    for (uint64_t i = 0; i < n; i++) fputc(hi > lo ? (int)((d[i] - lo) / (hi - lo) * 255.0f) : 0, f);
    fclose(f);
    LOG("[vk] saved %s (%ux%u depth %.6f..%.6f)\n", path, b->width, b->height, lo, hi);
}

// [XCDE] (debug) XCDE_WATCH_FS=<fs hash>: the depth image of that shader's draw is watched; every later Vulkan write to it
// (copies, blits, clears, render passes using it) is logged with its call site.
void vk_watch(VkImage dst, const char *site) {
    if (g_watch_img && dst == g_watch_img && g_debug_frame) LOG("[watch] write to watched image at %s (pass %d)\n", site, debug_pass_no);
}

// [XCDE] (debug) histogram of a D16 / D32 depth image: the distinct values and how many pixels hold each
static void debug_depth_hist(TexBackend *b, const char *what) {
    vk_end_pass();  // (no copies inside a render pass)
    if (!b || !b->image || !(b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) return;
    bool d16 = b->format == VK_FORMAT_D16_UNORM;
    if (!d16 && b->format != VK_FORMAT_D32_SFLOAT) { LOG("[depth] %s: format %d not handled\n", what, (int)b->format); return; }
    uint64_t n = (uint64_t)b->width * b->height;
    VkSpan out = vk_readback(n * (d16 ? 2 : 4));
    memset(out.ptr, 0xAB, n * (d16 ? 2 : 4));  // sentinel: a region the copy does not write stays 0xABAB
    VkCommandBuffer cb = vk_cmd();
    vk_tex_transition(cb, b, VK_IMAGE_LAYOUT_GENERAL);
    vk_full_barrier(cb);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1}, .imageExtent = {b->width, b->height, 1}};
    vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    static uint32_t val[4096]; static uint64_t cnt[4096];
    int nv = 0;
    for (uint64_t i = 0; i < n; i++) {
        uint32_t v = d16 ? ((const uint16_t *)out.ptr)[i] : ((const uint32_t *)out.ptr)[i];
        int k = 0;
        while (k < nv && val[k] != v) k++;
        if (k == nv) { if (nv == 4096) continue; val[nv++] = v; cnt[k] = 0; }
        cnt[k]++;
    }
    {   // the image itself as a P5 map (values mod 256 x 4, so that neighbouring classes differ visibly)
        char fn[128]; snprintf(fn, sizeof fn, "build/depth_%s.pgm", getenv("XCDE_DEPTH_HIST"));
        FILE *pf = fopen(fn, "wb");
        if (pf) {
            fprintf(pf, "P5 %u %u 255\n", b->width, b->height);
            for (uint64_t i = 0; i < n; i++) { uint32_t v = d16 ? ((const uint16_t *)out.ptr)[i] : ((const uint32_t *)out.ptr)[i]; fputc(v == 0 ? 0 : (int)(64 + (v * 4) % 192), pf); }
            fclose(pf);
        }
    }
    LOG("[depth] %s img %p %ux%u %s: %d distinct values\n", what, (void *)b->image, b->width, b->height, d16 ? "D16" : "D32", nv);
    for (int rank = 0; rank < 12 && rank < nv; rank++) {
        int best = -1;
        for (int k = 0; k < nv; k++) if (cnt[k] && (best < 0 || cnt[k] > cnt[best])) best = k;
        if (best < 0) break;
        if (d16) LOG("[depth]   %5u (%.7f)  x%llu\n", val[best], val[best] / 65535.0, (unsigned long long)cnt[best]);
        else { float f; memcpy(&f, &val[best], 4); LOG("[depth]   %.7f  x%llu\n", f, (unsigned long long)cnt[best]); }
        cnt[best] = 0;
    }
}

// [XCDE] (debug) histogram of the stencil plane of a depth-stencil image
static void debug_stencil_hist(TexBackend *b, const char *what) {
    vk_end_pass();  // (no copies inside a render pass)
    if (!b || !b->image || !(b->aspect & VK_IMAGE_ASPECT_STENCIL_BIT)) return;
    uint64_t n = (uint64_t)b->width * b->height;
    VkSpan out = vk_readback(n);
    VkCommandBuffer cb = vk_cmd();
    vk_tex_transition(cb, b, VK_IMAGE_LAYOUT_GENERAL);
    vk_full_barrier(cb);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1}, .imageExtent = {b->width, b->height, 1}};
    vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    uint64_t cnt[256] = {0};
    for (uint64_t i = 0; i < n; i++) cnt[((const uint8_t *)out.ptr)[i]]++;
    {
        FILE *pf = fopen("build/stencil.pgm", "wb");
        if (pf) { fprintf(pf, "P5 %u %u 255\n", b->width, b->height); fwrite(out.ptr, 1, n, pf); fclose(pf); }
    }
    LOG("[stencil] %s %ux%u:", what, b->width, b->height);
    for (int v = 0; v < 256; v++) if (cnt[v]) LOG(" %#x:x%llu", v, (unsigned long long)cnt[v]);
    LOG("\n");
}

// (debug) LARECOMP_COPY_TRACE=<frame>: draws' attachments / sampled textures, copies and snapshots of that frame ("[ct]")
static bool ct_on(void) {
    static const char *e = (const char *)1;
    if (e == (const char *)1) e = getenv("LARECOMP_COPY_TRACE");
    if (!e) return false;
    static uint64_t memo_f = ~0ull;
    static bool memo;
    uint64_t f = renderer_present_count();
    if (f == memo_f) return memo;
    memo_f = f;
    memo = false;
    for (const char *p = e; *p;) {
        if ((uint64_t)strtoll(p, (char **)&p, 10) == f) { memo = true; break; }
        if (*p == ',') p++; else break;
    }
    if (memo) LOG("[ct] ===== frame %llu\n", (unsigned long long)f);
    return memo;
}
static void ct_draw(Prog *pr, const char *what) {
    LOG("[ct] %s fs %016llx rt", what, (unsigned long long)g_cur_fs_hash);
    for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) LOG(" c%d=%p/%#x", i, (void *)st.rt.color[i], st.rt.color[i]->format);
    if (st.rt.depth) LOG(" d=%p/%#x%s", (void *)st.rt.depth, st.rt.depth->format, st.ds[0] && st.ds[1] ? "W" : "");
    LOG(" cm %08x vp %.0f %.0f %.0f %.0f sc %d %d %d %d | tex", st.channel_mask, st.viewport[0][0], st.viewport[0][1], st.viewport[0][2],
        st.viewport[0][3], st.scissor[0][0], st.scissor[0][1], st.scissor[0][2], st.scissor[0][3]);
    ShaderInfo *infos[2] = {pr->vi, pr->fi};
    for (int sg = 0; sg < 2; sg++)
        for (int i = 0; i < (infos[sg] ? infos[sg]->ntex : 0); i++) {
            NvnTexture *t = shader_texture_object(sg, &infos[sg]->tex[i]);
            if (t) LOG(" %s%p/%#x", sg ? "" : "v:", (void *)t, t->format);
        }
    LOG("\n");
}

// ================================================================== copy elision (depth copies)
// The game copies its main depth buffer whole, every frame, into textures that are then only sampled while the
// source keeps its depth (the water / transparency depth input), or that get their depth cleared right away
// (stencil kept). At 3x internal resolution each such copy is ~0.15 ms of pure bandwidth. Instead of copying, the
// destination becomes an alias: sampling it (and copying from it) reads the source's image. The alias ends before
// anything changes either side:
//   - the source is about to be overwritten whole (both aspects cleared): the two images swap - the destination
//     keeps the contents without a copy, the source is cleared in the destination's old image;
//   - the destination is about to be overwritten in some aspects (its depth cleared): only the other aspects are
//     copied (stencil, a quarter of the bytes);
//   - anything else (a draw writing depth / stencil, a partial clear, a copy or upload into either, the
//     destination bound as an attachment, a texture freed or reallocated): the real copy is made first.
// Only same-size, same-format, single-level, single-sample depth/stencil images, whole-image copies.
// LARECOMP_VK_COPY_OPT=0: always copy (the old behaviour).
typedef struct { NvnTexture *src, *dst; VkImage simg, dimg; } CopyAlias;
extern uint32_t vk_view_gen;
static CopyAlias aliases[8];
static int naliases;
static uint64_t stat_alias_made, stat_alias_renamed, stat_alias_partial, stat_alias_copied;

static int copy_opt(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_VK_COPY_OPT"); on = e && *e ? atoi(e) : 1; }
    return on;
}

// still valid: both textures keep the images the alias was made with (a resolution change reallocates them)
static bool alias_valid(const CopyAlias *a) {
    const TexBackend *s = a->src->backend, *d = a->dst->backend;
    return s && d && s->image == a->simg && d->image == a->dimg;
}

static void alias_drop(int i) {
    aliases[i] = aliases[--naliases];
    vk_view_gen++;  // (exec.c's per-frame view memo: the destination's views change)
}

// the real copy of the aspects asked for, into the destination's own image
static void alias_copy(CopyAlias *a, VkImageAspectFlags aspects, const char *why) {
    TexBackend *s = a->src->backend, *d = a->dst->backend;
    aspects &= d->aspect;
    if (!aspects) return;
    if (fb_regions) feedback_forget_image(d->image);
    vk_end_pass();
    st.rt_dirty = true;
    VkCommandBuffer cb = vk_cmd();
    vk_tex_transition(cb, s, VK_IMAGE_LAYOUT_GENERAL);
    vk_tex_transition(cb, d, VK_IMAGE_LAYOUT_GENERAL);
    vk_full_barrier(cb);
    gp_mark(cb, "copy texture (deferred, %s%s) %ux%u", why, aspects == d->aspect ? "" : ", stencil only", a->dst->width, a->dst->height);
    VkImageCopy c = {.srcSubresource = {aspects, 0, 0, 1}, .dstSubresource = {aspects, 0, 0, 1}, .extent = {d->width, d->height, 1}};
    vk_watch(d->image, "exec.c:1814 vkCmdCopyImage"); vkCmdCopyImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    if (aspects == d->aspect) stat_alias_copied++; else stat_alias_partial++;
    if (ct_on()) LOG("[ct] alias copy %p -> %p aspects %#x (%s)\n", (void *)a->src, (void *)a->dst, aspects, why);
}

// t is about to be written; full: the aspects of it the write overwrites whole (0: unknown / partial)
static void alias_before_write(NvnTexture *t, VkImageAspectFlags full, const char *why) {
    if (!naliases || !t) return;
    for (int i = naliases - 1; i >= 0; i--) {
        CopyAlias *a = &aliases[i];
        if (!alias_valid(a)) { alias_drop(i); continue; }
        if (a->dst != t) continue;
        // (LARECOMP_VK_COPY_OPT=2: all aspects even then - for comparing the stencil-only copy's cost)
        alias_copy(a, ((TexBackend *)t->backend)->aspect & (copy_opt() == 2 ? ~0u : ~full), why);
        alias_drop(i);
    }
    NvnTexture *heir = NULL;  // t overwritten whole: one destination can take its image instead of a copy
    const TexBackend *src = t->backend;
    if (src && (src->aspect & ~full) == 0) {
        for (int i = 0; i < naliases && !heir; i++) {
            CopyAlias *a = &aliases[i];
            // Layout is tracked per backend, not per VkImage. For different
            // layouts the real copy does the transitions instead of swapping.
            if (a->src == t && src->cur_layout == ((TexBackend *)a->dst->backend)->cur_layout)
                heir = a->dst;
        }
    }
    for (int i = naliases - 1; i >= 0; i--) {
        CopyAlias *a = &aliases[i];
        if (a->src != t || a->dst == heir) continue;
        alias_copy(a, ((TexBackend *)a->dst->backend)->aspect, why);
        alias_drop(i);
    }
    int rename = -1;
    for (int i = 0; i < naliases; i++) if (heir && aliases[i].src == t && aliases[i].dst == heir) rename = i;
    if (rename >= 0) {
        CopyAlias *a = &aliases[rename];
        TexBackend *s = a->src->backend, *d = a->dst->backend;
        // Copying to other destinations above can change the source layout.
        if (s->cur_layout != d->cur_layout) {
            alias_copy(a, d->aspect, why);
            alias_drop(rename);
            return;
        }
        vk_end_pass();
        st.rt_dirty = true;
        VkImage im = s->image; s->image = d->image; d->image = im;
        VmaAllocation m = s->mem; s->mem = d->mem; d->mem = m;
        // Transfer the read/write epochs along with the physical image.
        uint32_t we = s->w_epoch, re = s->r_epoch, wa = s->w_att;
        s->w_epoch = d->w_epoch; s->r_epoch = d->r_epoch; s->w_att = d->w_att;
        d->w_epoch = we; d->r_epoch = re; d->w_att = wa;
        vk_views_forget(s);
        vk_views_forget(d);
        stat_alias_renamed++;
        if (ct_on()) LOG("[ct] alias rename %p -> %p (%s)\n", (void *)a->src, (void *)a->dst, why);
        alias_drop(rename);
    }
}

// the texture whose image holds t's contents (t itself unless it is an alias)
static NvnTexture *alias_read(NvnTexture *t) {
    for (int i = 0; i < naliases; i++)
        if (aliases[i].dst == t) {
            if (alias_valid(&aliases[i])) return aliases[i].src;
            alias_drop(i);
            return t;
        }
    return t;
}

// copy_texture: a whole-image copy that can be an alias instead (true: done)
static bool alias_make(NvnTexture *src, NvnTexture *dst, TexBackend *s, TexBackend *d) {
    if (!copy_opt() || src == dst) return false;
    if (!(s->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))) return false;
    if (s->format != d->format || s->width != d->width || s->height != d->height || s->aspect != d->aspect || s->levels != 1 ||
        d->levels != 1 || s->layers != 1 || d->layers != 1 || s->depth != 1 || d->depth != 1 || s->samples != 1 || d->samples != 1 ||
        s->base_type != d->base_type || s->presented || d->presented || !s->image || !d->image || !s->gpu_owned || !d->gpu_owned)
        return false;
    // the destination's previous contents (or alias) are replaced whole; a destination that is itself the source of
    // aliases gets those resolved first
    alias_before_write(dst, d->aspect, "copy dst");
    src = alias_read(src);  // (a copy of an alias: of its source)
    s = src->backend;
    if (src == dst) return true;  // (copied back onto itself)
    if (naliases == (int)(sizeof aliases / sizeof aliases[0])) return false;
    aliases[naliases++] = (CopyAlias){src, dst, s->image, d->image};
    vk_view_gen++;
    stat_alias_made++;
    return true;
}

// textures.c: t is being freed - an alias source hands its contents over first
void vk_alias_texture_destroyed(NvnTexture *t) {
    if (naliases) alias_before_write(t, 0, "freed");
}
void vk_alias_reset(void) { naliases = 0; }  // (reboot: every texture goes)

// (renderer_stats, once per stats interval) copies made aliases / renamed / partly or fully copied later
void vk_alias_stats(void) {
    static int n;
    if (!stat_alias_made || (n++ > 5 && n % 30)) return;
    LOG("[vk] copy alias: %llu made, %llu renamed, %llu stencil-only, %llu copied later (live %d)\n",
        (unsigned long long)stat_alias_made, (unsigned long long)stat_alias_renamed, (unsigned long long)stat_alias_partial,
        (unsigned long long)stat_alias_copied, naliases);
    stat_alias_made = stat_alias_renamed = stat_alias_partial = stat_alias_copied = 0;
}

// draws: attachments written (or a destination bound at all) end the aliases involved
static void alias_draw_check(void) {
    if (!naliases) return;
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i]) alias_before_write(st.rt.color[i], 0, "color target");
    NvnTexture *d = st.rt.depth;
    if (!d) return;
    bool writes = (st.ds[0] && st.ds[1]) || (st.ds[3] && ((st.stencil_mask[0] | st.stencil_mask[1]) & 0xFF));
    bool is_dst = false;
    for (int i = 0; i < naliases; i++) is_dst |= aliases[i].dst == d;
    if (writes || is_dst) alias_before_write(d, 0, writes ? "depth write" : "dst bound");
}

// [XCDE] T161 (XCDE_FB_STATS): feedback snapshot kinds, counted per stats interval
static struct { char key[96]; uint64_t n; } fb_stats[64];
static int n_fb_stats;
static bool fb_stats_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("XCDE_FB_STATS") != NULL;
    return on != 0;
}
static void fb_stat_add(const char *key) {
    for (int i = 0; i < n_fb_stats; i++) if (!strcmp(fb_stats[i].key, key)) { fb_stats[i].n++; return; }
    if (n_fb_stats < 64) { snprintf(fb_stats[n_fb_stats].key, sizeof fb_stats[0].key, "%s", key); fb_stats[n_fb_stats++].n = 1; }
}
static void fb_stats_flush(void) {
    if (fb_region_copies || fb_region_skips || fb_region_full) {
        LOG("[fbregions] %llu partial copies, %llu unchanged snapshots, %llu full copies of tracked targets\n",
            (unsigned long long)fb_region_copies, (unsigned long long)fb_region_skips, (unsigned long long)fb_region_full);
        fb_region_copies = fb_region_skips = fb_region_full = 0;
    }
    if (fb_half_res_copies) {
        LOG("[fbregions] %llu half-resolution snapshots\n", (unsigned long long)fb_half_res_copies);
        fb_half_res_copies = 0;
    }
    if (fb_color_bytes || fb_snapshot_hits) {
        LOG("[fbtraffic] estimated color copy read+write %.1f MiB (4K and larger %.1f MiB), %llu snapshot reuses\n",
            fb_color_bytes / 1048576.0, fb_4k_color_bytes / 1048576.0, (unsigned long long)fb_snapshot_hits);
        fb_color_bytes = fb_4k_color_bytes = fb_snapshot_hits = 0;
    }
    if (!n_fb_stats) return;
    LOG("[fbstats]");
    for (int i = 0; i < n_fb_stats; i++) LOG(" | %s: %llu", fb_stats[i].key, (unsigned long long)fb_stats[i].n);
    LOG("\n");
    n_fb_stats = 0;
}

// [XCDE] T161: a texture bound both as an attachment and for sampling is only a feedback loop when the sampled levels /
// layers overlap the attachment's. Mip chains (bloom, depth of field downsamples) render level N while sampling level
// N-1 of the same texture: those were snapshotted on every draw (99.8 % of 8.2 M copies on the prologue route), and the
// snapshot holds only level 0, so they also sampled the wrong level.
static void view_range(const NvnTextureView *v, bool has, const NvnTexture *t, uint32_t *l0, uint32_t *l1, uint32_t *y0, uint32_t *y1) {
    uint32_t nl = t->levels ? t->levels : 1, ny = t->depth > 1 ? 1 : (t->layout.layers ? t->layout.layers : 1);
    *l0 = 0, *l1 = nl, *y0 = 0, *y1 = ny;
    if (has && (v->setmask & 1)) { *l0 = v->base_level; *l1 = v->num_levels ? v->base_level + v->num_levels : nl; }
    if (has && (v->setmask & 2)) { *y0 = v->min_layer; *y1 = v->num_layers ? v->min_layer + v->num_layers : ny; }
}
static bool feedback_overlaps(int stage, ShaderTexture *st_, NvnTexture *t) {
    static int all = -1;  // LARECOMP_FEEDBACK_ANY_LEVEL=1: the old rule (any shared texture object)
    if (all < 0) all = getenv("LARECOMP_FEEDBACK_ANY_LEVEL") != NULL;
    if (all) return true;
    int slot = ((int)st_->handle_offset - 0x20) / 8;
    uint64_t h = (slot >= 0 && slot < 32) ? st.tex[stage][slot] : 0;
    if (st_->is_image) { int k = ((int)st_->handle_offset - 0x120) / 8; h = (k >= 0 && k < 8) ? st.img[stage][k] : 0; }
    NvnTexEntry *e = &((NvnTexEntry *)st.tpool->entries)[h & 0xFFFFF];
    uint32_t sl0, sl1, sy0, sy1;
    view_range(&e->view, e->has_view, t, &sl0, &sl1, &sy0, &sy1);
    const NvnTextureView *av = NULL;
    bool ahas = false;
    if (t == st.rt.depth) av = &st.rt.dview, ahas = st.rt.has_dview;
    for (int i = 0; !av && i < st.rt.ncolor; i++) if (st.rt.color[i] == t) av = &st.rt.cview[i], ahas = st.rt.has_cview[i];
    if (!av) return false;
    uint32_t al0, al1, ay0, ay1;
    view_range(av, ahas, t, &al0, &al1, &ay0, &ay1);
    al1 = al0 + 1;  // (an attachment is one level)
    return sl0 < al1 && al0 < sl1 && sy0 < ay1 && ay0 < sy1;
}

// [XCDE] #7: the cached copy has an identity, single-level 2D view; reinterpreting views keep the native path.
static bool feedback_identity_view(int stage, const ShaderTexture *tex, const NvnTexture *t) {
    int slot = ((int)tex->handle_offset - 0x20) / 8;
    if (slot < 0 || slot >= 32 || !st.tpool) return false;
    uint64_t h = st.tex[stage][slot];
    uint32_t tic = h & 0xFFFFF;
    if (!h || tic >= (uint32_t)st.tpool->count) return false;
    const NvnTexEntry *e = &((NvnTexEntry *)st.tpool->entries)[tic];
    const NvnTextureView *v = e->has_view ? &e->view : NULL;
    if (v && (((v->setmask & 4) && v->format != t->format) ||
              ((v->setmask & 1) && v->base_level) || ((v->setmask & 2) && v->min_layer))) return false;
    const uint8_t *sw = v && (v->setmask & 8) ? v->swizzle : t->swizzle;
    for (int i = 0; i < 4; i++) if (sw[i] <= 5 && sw[i] != 2 + i) return false;
    return true;
}

static bool projected_feedback_binding(const Prog *program, int stage, int slot, const NvnTexture *texture) {
    if (stage != 1 || naliases) return false;
    if (program->projected_feedback && (unsigned)slot < 13) {
        static const int attachments[][13] = {
            [FEEDBACK_PROJECTED_MATERIAL] = {-1, -1, -1, -1, 4, -1, 2, 0, 1, -1, -1, -1, -1},
            [FEEDBACK_PROJECTED_SURFACE] = {4, 2, 0, 1, -1, -1, -1, -1, -1, -1, -1, -1, -1},
            [FEEDBACK_PROJECTED_DETAIL] = {-1, -1, 4, -1, 2, 0, 1, -1, -1, -1, -1, -1, -1},
            [FEEDBACK_PROJECTED_BOUNDS_ONLY] = {-1, -1, -1, -1, -1, 4, -1, 2, 1, 0, -1, -1, -1},
            [FEEDBACK_PROJECTED_BOUNDS_ONLY2] = {-1, -1, -1, -1, -1, -1, -1, -1, -1, 4, 2, 1, 0},
        };
        int color = attachments[program->projected_feedback][slot];
        if (color >= 0 && color < st.rt.ncolor && st.rt.color[color] == texture &&
            (!st.rt.has_cview[color] || !(st.rt.cview[color].setmask & 4) ||
             st.rt.cview[color].format == texture->format))
            return true;
    }
    if ((unsigned)slot < 64 && (program->own_pixel_feedback_mask & (1ull << slot))) {
        for (int color = 0; color < st.rt.ncolor; color++) {
            if (st.rt.color[color] == texture &&
                (!st.rt.has_cview[color] || !(st.rt.cview[color].setmask & 4) ||
                 st.rt.cview[color].format == texture->format))
                return true;
        }
    }
    return false;
}

static bool feedback_identifier_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '_';
}

// A later material can reuse a smaller snapshot if it only performs normalized
// filtered reads. Exclude direct texel addressing and uses of the image size.
static bool feedback_filtered_binding(Prog *program, int slot) {
    if (!program->fragment_translated || (unsigned)slot >= 64) return false;
    uint64_t bit = 1ull << slot;
    if (program->feedback_checked & bit) return (program->feedback_filtered & bit) != 0;
    program->feedback_checked |= bit;
    const char *source = program->fi->msl;
    char symbol[12], size_helper[16];
    snprintf(symbol, sizeof symbol, "t%d", slot);
    snprintf(size_helper, sizeof size_helper, "tsize%d(", slot);
    const char *helper = strstr(source, size_helper);
    if (!helper || strstr(helper + strlen(size_helper), size_helper)) return false;
    size_t length = strlen(symbol);
    bool sampled = false;
    for (const char *at = source; (at = strstr(at, symbol)); at += length) {
        if ((at != source && feedback_identifier_char(at[-1])) || feedback_identifier_char(at[length])) continue;
        if (at[length] == ';' && at - source >= 10 && !memcmp(at - 10, "sampler2D ", 10)) continue;
        if (at - source >= 12 && !memcmp(at - 12, "textureSize(", 12) && at[length] == ',') continue;
        if (at - source >= 8 && !memcmp(at - 8, "texture(", 8) && at[length] == ',') sampled = true;
        else if (at - source >= 11 && !memcmp(at - 11, "textureLod(", 11) && at[length] == ',') sampled = true;
        else return false;
    }
    if (sampled) program->feedback_filtered |= bit;
    return sampled;
}

// [XCDE] Phase 0 diagnostics: does the fragment shader source actually reference texture slot N (not just declare it)?
// Used to tell which of the attachments a feedback snapshot copies are really sampled by the draw.
static bool feedback_binding_used(const Prog *program, int stage, int slot) {
    if (stage != 1 || !program->fragment_translated || slot < 0 || slot >= 64) return false;
    const char *source = program->fi->msl;
    if (!source) return false;
    char symbol[12];
    snprintf(symbol, sizeof symbol, "t%d", slot);
    size_t length = strlen(symbol);
    for (const char *at = source; (at = strstr(at, symbol)); at += length) {
        if ((at != source && feedback_identifier_char(at[-1])) || feedback_identifier_char(at[length])) continue;
        if (at[length] == ';' && at - source >= 10 && !memcmp(at - 10, "sampler2D ", 10)) continue;
        if (at - source >= 12 && !memcmp(at - 12, "textureSize(", 12) && at[length] == ',') continue;
        return true;
    }
    return false;
}

static bool feedback_slot_used(Prog *program, int slot) {
    if (!program->fragment_translated || (unsigned)slot >= 64) return true;
    return (program->fi->sampled_tex_mask & (1ull << slot)) != 0;
}

static VkExtent2D feedback_extent(Prog *program, int stage, int slot, const NvnTexture *texture,
                                  const TexBackend *source, const Snap *existing, bool cached, uint64_t frame) {
    bool projected = cached && program->projected_feedback &&
                     program->projected_feedback < FEEDBACK_PROJECTED_BOUNDS_ONLY &&
                     projected_feedback_binding(program, stage, slot, texture);
    if (cached && existing && !existing->region_only && existing->visibility == feedback_visibility &&
        existing->frame == frame && existing->source_image == source->image && existing->copy.format == source->format &&
        !getenv("XCDE_FB_HALF_RES")) {
        // Keep the resolution selected for this visibility epoch. Changing it
        // here would take a new snapshot after an earlier draw already wrote.
        if (existing->copy.width == source->width) return (VkExtent2D){source->width, source->height};
        if (stage == 1 && feedback_filtered_binding(program, slot)) projected = true;
    }
    return snapshot_extent(source, projected);
}

// [XCDE] #7 (GitHub issue #7, the 1-2 px coloured dots on rocks and walls). A draw that samples one of its own
// attachments used to read it in GENERAL layout while writing it. That is undefined in Vulkan; AMD drivers keep colour
// compression on such images and the sampler can read unresolved data. Now:
//  - colour attachments a draw samples but does not write: native VK_EXT_attachment_feedback_loop_layout (layout,
//    usage bit, pipeline flag), plus a by-region dependency (dynamic rendering local read) or a pass restart so earlier
//    writes are visible;
//  - colour attachments the draw's fragment shader also writes: a copy, reused by every later draw of the same frame
//    until the next guest visibility boundary (feedback_visibility: barrier, storage-image write, host upload). The
//    previous "one copy per texture and frame" reuse ignored writes in between and could bind stale pixels;
//  - depth, vertex-stage reads, storage-bound images and devices without the extension: copies, as before.
// XCDE_FEEDBACK_CACHE=0: no cached copies (native reads only). LARECOMP_FEEDBACK_DIRECT=0: copies only.
static bool copy_barrier_full(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("XCDE_COPY_BARRIER_FULL"); on = e && atoi(e) != 0; }
    return on != 0;
}

static bool resolve_feedback(Prog *pr, NvnTexture **out_tex) {
    bool native_color = false;  // one dependency for all native feedback slots of this draw
    uint32_t mask = 0;
    uint64_t frame = renderer_present_count();
    static int cache_self = -1;
    if (cache_self < 0) {
        const char *e = getenv("XCDE_FEEDBACK_CACHE"); cache_self = !e || atoi(e) != 0;
        LOG("[vk] colour self-feedback: %s\n", cache_self ? "visibility-scoped copies" : "native feedback reference");
    }
    nfeedback = 0;
    fbb_np = 0;
    fbb_region_bound = false;
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_NO_FEEDBACK") != NULL;
    if (off) return false;
    bool collect_stats = fb_stats_on();
    ShaderInfo *infos[2] = {pr->vi, pr->fi};
    struct FbPend {
        NvnTexture *t; TexBackend *src, *dst; Snap *snap; VkImageAspectFlags sa;
        VkPipelineStageFlags2 dst_stages; int si, idx;
        VkRect2D rect;
        bool track, partial, proj;
    };
    struct FbPend pend[9];  // (nfeedback caps at 9 per call)
    int np = 0;
    bool draw_shareable = false;
    uint32_t storage_mask = 0;  // colour attachments also bound as storage images: those need GENERAL
    if (__builtin_expect(pr->has_images, 0)) {
        for (int sg = 0; sg < 2; sg++)
            for (int i = 0; i < infos[sg]->ntex; i++) {
                if (!infos[sg]->tex[i].is_image) continue;
                NvnTexture *t = shader_texture_object(sg, &infos[sg]->tex[i]);
                for (int k = 0; k < st.rt.ncolor; k++) if (t && t == st.rt.color[k]) storage_mask |= 1u << k;
            }
    }
    int out_pos = 0;
    for (int sg = 0; sg < 2; sg++) {
        int ntex = infos[sg]->ntex;
        for (int i = 0; i < ntex; i++) {
            NvnTexture *t = shader_texture_object(sg, &infos[sg]->tex[i]);
            if (i < 64) out_tex[out_pos++] = t;
            if (infos[sg]->tex[i].is_image) continue;  // (storage access is tracked separately; it is not sampled feedback)
            if (!is_attachment(t) || !feedback_overlaps(sg, &infos[sg]->tex[i], t)) continue;
            static int direct = -1;  // 1: native feedback layout allowed for colour; 0: copies only
            if (direct < 0) {
                const char *e = getenv("LARECOMP_FEEDBACK_DIRECT");
                direct = e ? atoi(e) != 0 : 1;
                LOG("[vk] colour attachment feedback: %s\n", !direct ? "copies (LARECOMP_FEEDBACK_DIRECT=0)" :
                    g_vk.feedback_loop ? "native feedback layout" : "copies (no VK_EXT_attachment_feedback_loop_layout)");
            }
            bool storage_bound = false;
            for (int k = 0; k < st.rt.ncolor; k++)
                if (st.rt.color[k] == t && (storage_mask & (1u << k))) storage_bound = true;
            bool cached_color = false;  // a self-writing material: one stable copy until the next visibility boundary
            if (cache_self && sg == 1 && !storage_bound && t != st.rt.depth &&
                infos[sg]->tex[i].type == TEXTYPE_2D && t->levels <= 1 && t->depth <= 1 &&
                feedback_slot_used(pr, i) &&
                feedback_identity_view(sg, &infos[sg]->tex[i], t))
                for (int k = 0; k < st.rt.ncolor; k++)
                    if (st.rt.color[k] == t && ((pr->fi->out_mask & st.channel_mask) >> (k * 4) & 0xF)) cached_color = true;
            if (!cached_color && direct && g_vk.feedback_loop && sg == 1 && t != st.rt.depth && !storage_bound) {
                TexBackend *fb = vk_tex(t, true);
                if (fb && !fb->has_feedback && !fb->feedback_failed) {
                    vk_end_pass();
                    st.rt_dirty = true;
                    vk_tex_add_feedback(t, vk_cmd());
                }
                if (fb && fb->has_feedback) {
                    for (int k = 0; k < st.rt.ncolor; k++) if (st.rt.color[k] == t) mask |= 1u << k;
                    native_color = true;
                    continue;
                }
            }
            bool have = false;
            VkPipelineStageFlags2 sg_stage = sg == 0 ? VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT : VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
            for (int k = 0; k < nfeedback; k++) {
                if (feedback_tex[k] == t) {
                    have = true;
                    for (int j = 0; j < np; j++) if (pend[j].t == t) pend[j].dst_stages |= sg_stage;
                }
            }
            if (have || nfeedback == 9) continue;
            static int nosnap = -1;
            if (nosnap < 0) nosnap = getenv("LARECOMP_NO_SNAPSHOT_REUSE") != NULL;
            Snap *existing = NULL;
            for (int k = 0; k < nsnaps; k++) {
                Snap *sk = &snaps[k];
                if (sk->key != t || !sk->copy.image) continue;
                bool sk_ep = sk->visibility == feedback_visibility && sk->frame == frame;
                if (sk_ep && (!sk->region_only || fbb_replay)) { existing = sk; break; }
                if (!existing || (sk->frame == frame && existing->frame != frame)) existing = sk;
            }
            // Resolve queued CPU pixels and any resize BEFORE checking the stamps: upload_pending advances
            // feedback_visibility, so a cached read cannot hide a movie frame or other host update of this frame.
            TexBackend *src = vk_tex(t, true);
            if (!src) continue;
            int si = -1;
            for (int k = 0; k < 8; k++) if (snap_tex[k] == t) si = k;
            bool self_write = t == st.rt.depth && st.ds[0] && st.ds[1];
            VkImageAspectFlags sa = src->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : src->aspect;
            const FormatInfo *format = nvn_format_info(t->format);
            VkExtent2D extent = feedback_extent(pr, sg, i, t, src, existing, cached_color && !nosnap, frame);
            bool half = extent.width != src->width;
            bool track = fb_regions && !half && !nosnap && cached_color && !naliases && !src->has_storage &&
                src->aspect == VK_IMAGE_ASPECT_COLOR_BIT && src->width >= 1920 && src->height >= 1080 &&
                src->layers == 1 && src->levels == 1 && src->depth == 1 && src->samples == 1 &&
                format->kind == FMT_COLOR;
            bool tracked = track && existing && existing->source_image == src->image &&
                existing->frame == frame && existing->tracked_writes == feedback_untracked_writes;
            bool epoch_hit = cached_color && existing && existing->visibility == feedback_visibility &&
                existing->frame == frame && existing->source_image == src->image &&
                existing->copy.width == extent.width && existing->copy.height == extent.height && existing->copy.format == src->format;
            bool clean = tracked && !existing->dirty.extent.width;
            if (epoch_hit) draw_shareable = true;  // (T-FB-BOUNDS statistics: an earlier copy of this epoch exists)
            if (!nosnap && existing && (!existing->region_only || fbb_replay) &&
                (epoch_hit || clean || (!cached_color && si >= 0 && (snap_ok[si] || self_write)))) {
                if (collect_stats) fb_snapshot_hits++;
                if (existing->region_only) fbb_region_bound = true;  // (T-FB-BOUNDS: this draw only - no fast path / batch)
                if (clean && !epoch_hit) {
                    fb_region_skips++;
                    existing->visibility = feedback_visibility;
                }
                feedback_tex[nfeedback] = t;
                feedback_view[nfeedback++] = snapshot_view(existing);
                continue;
            }
            stat_feedback_copies++;
            {   // [XCDE] T161: XCDE_FB_STATS=1 - what the feedback snapshots are (depth/colour, written by this draw?, why
                // the last copy was invalidated); logged with the per-2 s stats
                if (collect_stats) {
                    bool depth = t == st.rt.depth;
                    bool wr = depth ? (st.ds[0] && st.ds[1]) : false;
                    for (int c2 = 0; !depth && c2 < st.rt.ncolor; c2++)
                        if (st.rt.color[c2] == t)
                            wr |= ((pr->fi->out_mask >> (c2 * 4)) & 0xF) && ((st.channel_mask >> (c2 * 4)) & 0xF);
                    char key[96];
                    snprintf(key, sizeof key, "%s %s was=%s %ux%u f%#x fs %llx vs %llx", depth ? "depth" : "color", wr ? "rw" : "ro",
                             si >= 0 && snap_why[si] ? snap_why[si] : "new", src->width, src->height, t->format,
                             (unsigned long long)pr->code[1], (unsigned long long)pr->code[0]);
                    fb_stat_add(key);
                }
            }
            if (ct_on()) LOG("[ct] snapshot %p %ux%u (was %s, si %d)\n", (void *)t, src->width, src->height, si >= 0 ? snap_why[si] : "new", si);
            TexBackend *dst = snapshot_image(t, src, extent);  // (image creation only: the copy itself is deferred, see the flush)
            Snap *snap = NULL;
            for (int k = 0; k < nsnaps; k++) if (&snaps[k].copy == dst) snap = &snaps[k];
            // Stamps belong to the copy image: reallocation and non-draw writes can never reuse stale contents.
            if (si < 0) { static int rr; si = rr++ & 7; snap_tex[si] = t; }
            VkRect2D rect = {{0, 0}, {src->width, src->height}};
            bool partial = false;
            if (tracked && (uint64_t)(uint32_t)existing->dirty.offset.x + existing->dirty.extent.width <= src->width &&
                (uint64_t)(uint32_t)existing->dirty.offset.y + existing->dirty.extent.height <= src->height &&
                (uint64_t)existing->dirty.extent.width * existing->dirty.extent.height < (uint64_t)src->width * src->height) {
                rect = existing->dirty;
                partial = true;
            }
            bool proj = cached_color && !partial && sa == VK_IMAGE_ASPECT_COLOR_BIT && projected_feedback_binding(pr, sg, i, t);
            pend[np++] = (struct FbPend){t, src, dst, snap, sa, sg_stage, si, nfeedback, rect, track, partial, proj};
            feedback_tex[nfeedback] = t;  // (reserved: a second slot sampling t in this call must not queue another copy)
            feedback_view[nfeedback++] = VK_NULL_HANDLE;  // (filled by the flush below)
        }
    }
    // [XCDE] T-FB-BOUNDS: copies of own-pixel projected reads wait for the draw call, which bounds them (fbb_record)
    if ((pr->projected_feedback || pr->own_pixel_feedback_mask) && !fbb_replay && (np || draw_shareable)) {
        if (draw_shareable) pr->fbb_shared++;
        else pr->fbb_copies++;
        if (pr->fbb_copies + pr->fbb_shared >= 512) { pr->fbb_copies /= 2; pr->fbb_shared /= 2; }
    }
    if (collect_stats && np && fbb_on() && !fbb_replay && !fbb_eligible(pr)) {
        static uint64_t seen[16];
        static int nseen;
        bool known = false;
        for (int k = 0; k < nseen; k++) known |= seen[k] == pr->code[1];
        if (!known && nseen < 16) {
            seen[nseen++] = pr->code[1];
            LOG("[fbbounds] whole copies for fs %llx vs %llx: projected %d gs %d debug %d (%d copies) ntex %d hashes fs %016llx vs %016llx;",
                (unsigned long long)pr->code[1], (unsigned long long)pr->code[0], (int)pr->projected_feedback, pr->gi != NULL,
                (int)g_debug_frame, np, pr->fi->ntex,
                pr->fragment_translated ? (unsigned long long)glsl_projected_hash(pr->fi->msl) : 0ull,
                pr->vertex_translated ? (unsigned long long)glsl_projected_hash(pr->vi->msl) : 0ull);
            for (int c = 0; c < st.rt.ncolor; c++)
                for (int j = 0; j < pr->fi->ntex && j < 64; j++)
                    if (st.rt.color[c] && shader_texture_object(1, &pr->fi->tex[j]) == st.rt.color[c]) LOG(" slot %d=c%d", j, c);
            LOG("\n");
        }
    }
    if (np && fbb_eligible(pr)) {
        bool all = true;
        for (int k = 0; k < np && all; k++)
            all = pend[k].proj && pend[k].snap && pend[k].snap->storage && pend[k].src->samples == 1;
        if (!all && collect_stats) {
            static int nlog;
            if (nlog++ < 8)
                for (int k = 0; k < np; k++)
                    LOG("[fbbounds] not bounded: copy %d proj %d storage %d samples %u has_storage %d\n", k, pend[k].proj,
                        pend[k].snap ? pend[k].snap->storage : -1, pend[k].src->samples, pend[k].src->has_storage);
        }
        if (all) {
            for (int k = 0; k < np; k++) {
                struct FbPend *e = &pend[k];
                fbb_pend[k] = (struct FbbPend){e->t, e->src, e->dst, e->snap, e->si, e->dst_stages};
                e->snap->visibility = feedback_visibility;
                e->snap->frame = frame;
                e->snap->source_image = e->src->image;
                e->snap->dirty = (VkRect2D){0};
                e->snap->tracked_writes = 0;
                e->snap->region_only = true;
                feedback_tex[e->idx] = e->t;
                feedback_view[e->idx] = snapshot_view(e->snap);
                snap_ok[e->si] = true;
                snap_ok_mask |= (uint8_t)(1u << e->si);
            }
            fbb_np = np;
            fbb_region_bound = true;
            np = 0;
        }
    }
    // [XCDE] v12 (plan B, #7): flush of the pending copies: one end of pass and targeted barriers, then every copy.
    if (np) {
        static int general_color_src = -1;
        if (general_color_src < 0) {
            const char *e = getenv("XCDE_FB_COLOR_SRC_GENERAL");
            general_color_src = e && atoi(e) != 0;
        }
        if (stg_trace_on() && stg_trace_room()) {  // [XCDE] Phase 0: what is copied vs. what the fragment shader samples
            LOG("[fb] f%llu fs %llx vs %llx: %d copies, %d colour targets, depth %d;",
                (unsigned long long)renderer_present_count(), (unsigned long long)pr->code[1],
                (unsigned long long)pr->code[0], np, st.rt.ncolor, st.rt.depth ? 1 : 0);
            for (int i = 0; i < st.rt.ncolor; i++) {
                NvnTexture *t = st.rt.color[i];
                if (!t) continue;
                bool copy = false;
                for (int k = 0; k < np; k++) copy |= pend[k].t == t;
                LOG(" c%d%s sample[", i, copy ? "*" : "");
                for (int j = 0; j < pr->fi->ntex && j < 64; j++)
                    if (shader_texture_object(1, &pr->fi->tex[j]) == t && feedback_binding_used(pr, 1, j))
                        LOG("%d,", j);
                LOG("]");
            }
            if (st.rt.depth) {
                bool copy = false;
                for (int k = 0; k < np; k++) copy |= pend[k].t == st.rt.depth;
                LOG(" d%s sample[", copy ? "*" : "");
                for (int j = 0; j < pr->fi->ntex && j < 64; j++)
                    if (shader_texture_object(1, &pr->fi->tex[j]) == st.rt.depth && feedback_binding_used(pr, 1, j))
                        LOG("%d,", j);
                LOG("]");
            }
            LOG("\n");
        }
        bool was_untracked = !in_pass && pass_untracked;
        uint64_t writes_before_flush = feedback_untracked_writes;
        flush_pending_clear();
        vk_end_pass();
        for (int k = 0; k < np; k++) {
            if (pend[k].partial && (feedback_untracked_writes != writes_before_flush ||
                pend[k].snap->tracked_writes != feedback_untracked_writes)) {
                pend[k].partial = false;
                pend[k].rect = (VkRect2D){{0, 0}, {pend[k].src->width, pend[k].src->height}};
            }
        }
        VkCommandBuffer cb = vk_cmd();
        {
            VkImageMemoryBarrier2 imb[18];
            int ni = 0;
            bool full = copy_barrier_full();
            for (int k = 0; k < np; k++) {
                struct FbPend *e = &pend[k];
                bool is_depth = (e->src->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0;
                VkPipelineStageFlags2 src_st = full ? VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT
                    : is_depth ? (VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT)
                               : (VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT |
                                  (e->src->has_storage ? (VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT) : 0));
                VkAccessFlags2 src_ac = full ? VK_ACCESS_2_MEMORY_WRITE_BIT
                    : is_depth ? (VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT)
                               : (VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT |
                                  (e->src->has_storage ? VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT : 0));
                VkImageLayout src_old = e->src->cur_layout ? e->src->cur_layout : VK_IMAGE_LAYOUT_GENERAL;
                bool optimal_src = vk_optimal_layouts_on() && !e->src->has_storage && (is_depth || !general_color_src);
                VkImageLayout src_new = optimal_src ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
                imb[ni++] = (VkImageMemoryBarrier2){.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                    .srcStageMask = src_st, .srcAccessMask = src_ac,
                    .dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT, .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT,
                    .oldLayout = src_old, .newLayout = src_new,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = e->src->image, .subresourceRange = {e->src->aspect, 0, 1, 0, 1}};
                e->src->cur_layout = src_new;
                // [XCDE] Snapshot dst: discard stale contents via UNDEFINED -> TRANSFER_DST_OPTIMAL with execution-only
                // WAR (srcAccessMask = 0 avoids flushing L2/Infinity Cache before 4x 4K copies).
                imb[ni++] = (VkImageMemoryBarrier2){.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                    .srcStageMask = full ? VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT
                                         : (VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_GEOMETRY_SHADER_BIT |
                                            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT),
                    .srcAccessMask = e->partial ? VK_ACCESS_2_TRANSFER_WRITE_BIT : 0,
                    .dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                    .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT | (e->partial ? VK_ACCESS_2_TRANSFER_READ_BIT : 0),
                    .oldLayout = e->partial ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = e->dst->image, .subresourceRange = {e->src->aspect, 0, 1, 0, 1}};
            }
            VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = (uint32_t)ni, .pImageMemoryBarriers = imb};
            vkCmdPipelineBarrier2(cb, &di);
        }
        static const VkComponentMapping id = {0};
        // Use one mark for the batch so the timestamps don't serialize concurrent copies.
        if (g_gpuprof_frame) {
            int depth_copies = 0, half_copies = 0;
            bool same_extent = true;
            for (int k = 0; k < np; k++) {
                if (pend[k].sa & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) depth_copies++;
                if (pend[k].dst->width != pend[k].src->width) half_copies++;
                if (pend[k].src->width != pend[0].src->width || pend[k].src->height != pend[0].src->height)
                    same_extent = false;
            }
            if (half_copies)
                gp_mark(cb, "feedback snapshots (%d half-resolution color, %d other)", half_copies, np - half_copies);
            else if (same_extent)
                gp_mark(cb, "feedback snapshots (%d color, %d depth/stencil, %ux%u, fs %016llx pf=%d own=%#llx el=%d)",
                        np - depth_copies, depth_copies, pend[0].src->width, pend[0].src->height,
                        (unsigned long long)pr->fs_code_hash, (int)pr->projected_feedback,
                        (unsigned long long)pr->own_pixel_feedback_mask, (int)fbb_eligible(pr));
            else
                gp_mark(cb, "feedback snapshots (%d color, %d depth/stencil, mixed extents)",
                        np - depth_copies, depth_copies);
        }
        for (int k = 0; k < np; k++) {
            struct FbPend *e = &pend[k];
            VkOffset3D offset = {e->rect.offset.x, e->rect.offset.y, 0};
            VkImageCopy rg = {.srcSubresource = {e->src->aspect, 0, 0, 1}, .dstSubresource = {e->src->aspect, 0, 0, 1},
                              .srcOffset = offset, .dstOffset = offset, .extent = {e->rect.extent.width, e->rect.extent.height, 1}};
            bool half = e->dst->width != e->src->width;
            if (half) {
                VkImageBlit blit = {.srcSubresource = rg.srcSubresource, .dstSubresource = rg.dstSubresource,
                    .srcOffsets = {{0, 0, 0}, {(int32_t)e->src->width, (int32_t)e->src->height, 1}},
                    .dstOffsets = {{0, 0, 0}, {(int32_t)e->dst->width, (int32_t)e->dst->height, 1}}};
                vkCmdBlitImage(cb, e->src->image, e->src->cur_layout, e->dst->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
                fb_half_res_copies++;
            } else {
                vk_watch(e->dst->image, "exec.c:1954 vkCmdCopyImage");
                vkCmdCopyImage(cb, e->src->image, e->src->cur_layout, e->dst->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
            }
            if (collect_stats && e->src->aspect == VK_IMAGE_ASPECT_COLOR_BIT) {
                // Logical payload in both directions, before compression, caching and driver overhead.
                const FormatInfo *format = nvn_format_info(e->t->format);
                uint64_t blocks_x = ((uint64_t)rg.extent.width + format->bw - 1) / format->bw;
                uint64_t blocks_y = ((uint64_t)rg.extent.height + format->bh - 1) / format->bh;
                uint64_t write_blocks_x = half ? ((uint64_t)e->dst->width + format->bw - 1) / format->bw : blocks_x;
                uint64_t write_blocks_y = half ? ((uint64_t)e->dst->height + format->bh - 1) / format->bh : blocks_y;
                uint64_t bytes = (blocks_x * blocks_y + write_blocks_x * write_blocks_y) * format->bpb * e->src->samples;
                fb_color_bytes += bytes;
                if (e->src->width >= 3840 && e->src->height >= 2160) fb_4k_color_bytes += bytes;
            }
            if (e->partial) fb_region_copies++;
            else if (e->track) fb_region_full++;
            if (e->snap) {
                e->snap->visibility = feedback_visibility;
                e->snap->frame = frame;
                e->snap->source_image = e->src->image;
                e->snap->dirty = (VkRect2D){0};
                e->snap->tracked_writes = e->track ? feedback_untracked_writes : 0;
                e->snap->region_only = false;
            }
            if (g_debug_frame && (e->src->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) {
                static int nd;
                char path[128];
                snprintf(path, sizeof path, "build/fbdepth_%03d_src.pgm", nd++);
                debug_save_depth(e->src, path);
                cb = vk_cmd();
            }
            feedback_tex[e->idx] = e->t;
            feedback_view[e->idx] = e->snap ? snapshot_view(e->snap)
                                            : vk_image_view(e->dst, VK_IMAGE_VIEW_TYPE_2D, e->src->format, 0, 1, 0, 1, id, e->sa);
            snap_ok[e->si] = true;
            snap_ok_mask |= (uint8_t)(1u << e->si);
        }
        {
            VkImageMemoryBarrier2 imb[9];
            bool full = copy_barrier_full();
            for (int k = 0; k < np; k++) {
                struct FbPend *e = &pend[k];
                imb[k] = (VkImageMemoryBarrier2){.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                    .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                    .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                    .dstStageMask = full ? VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT : e->dst_stages,
                    .dstAccessMask = full ? (VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT) : VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                    .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = e->dst->image, .subresourceRange = {e->src->aspect, 0, 1, 0, 1}};
            }
            VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = (uint32_t)np, .pImageMemoryBarriers = imb};
            vkCmdPipelineBarrier2(cb, &di);
            if (!full && !was_untracked) pass_untracked = false;
        }
        st.rt_dirty = true;
    }
    static int fb_full = -1;
    if (fb_full < 0) { const char *e = getenv("XCDE_FB_BARRIER_FULL"); fb_full = e && atoi(e) != 0; }
    // Native feedback: the attachment layouts are chosen at begin_pass, so only a newly needed
    // feedback attachment restarts the pass (shrinking the set keeps the pass open).
    current_feedback_mask = mask;
    if (mask != draw_feedback_mask) {
        if (!in_pass || (mask & ~draw_feedback_mask) != 0) {
            if (in_pass) {
                vk_end_pass();
                st.rt_dirty = true;
                if (!fb_full) { pass_untracked = false; pass_hazard = true; }
            }
            draw_feedback_mask = mask;
        }
    }
    if (native_color && in_pass && !st.rt_dirty) {
        // Make earlier colour writes visible at the sampled pixel. A local-read dependency keeps the pass open;
        // without that feature the pass restarts, and its layout transitions provide the dependency.
        if (g_vk.feedback_local_read) {
            VkMemoryBarrier2 m = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                .dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT};
            VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT, .memoryBarrierCount = 1, .pMemoryBarriers = &m};
            vkCmdPipelineBarrier2(vk_cmd(), &d);
        } else {
            vk_end_pass();
            st.rt_dirty = true;
            if (!fb_full) { pass_untracked = false; pass_hazard = true; }
        }
    }
    return true;
}

// ================================================================== resource binding
static VkDescriptorBufferInfo ubo_span(VkSpan s, uint64_t size) {
    uint64_t max = g_vk.props.limits.maxUniformBufferRange;
    return (VkDescriptorBufferInfo){s.buf, s.off, size > max ? max : size};
}

// Constant buffer k of a stage (renderer.m bind_cbufs), copied into transient memory.
static VkDescriptorBufferInfo cbuf_info(int stage, ShaderInfo *si, int k, uint32_t gx, uint32_t gy, uint32_t gz) {
    static const uint8_t zeros[0x10000];
    if (k == 0) {
        uint64_t size = si->cbuf_size[0] > 0x800 ? 0x800 : (si->cbuf_size[0] ? si->cbuf_size[0] : 256);
        if (size < 0x500 && stage == 5) size = 0x500;
        // [XCDE] Perf: when sbufs for stage 0/1 haven't changed in this submission, skip 1.5 KB stack memset + memcmp.
        // Never hit or populate drv_c while gw_recording is active: gw_draw() temporarily redirects st.sbuf[0][0]
        // to a private CW_SLACK slot without bumping g_stage_sbuf_gen[0].
        static struct { uint64_t seq, gen, size; VkSpan span; } drv_c[2];
        if (stage < 2 && __builtin_expect(!cw_novr && !gw_recording && !g_debug_frame, 1)) {
            uint64_t seq = vk_pending_seq();
            if (drv_c[stage].seq == seq && drv_c[stage].gen == g_stage_sbuf_gen[stage] && drv_c[stage].size == size)
                return ubo_span(drv_c[stage].span, size);
        }
        uint32_t drv[0x800 / 4];
        uint64_t need = stage == 5 ? 0x410 : (0x110 + 0x100 * (stage == 1 ? 4 : 0) + 0x100);
        uint64_t zsz = size > need ? size : need;
        if (zsz > sizeof drv) zsz = sizeof drv;
        memset(drv, 0, zsz);
        if (stage == 5) {
            drv[0x200 / 4] = gx; drv[0x204 / 4] = gy; drv[0x208 / 4] = gz;
            for (int i = 0; i < 16; i++) {
                uint32_t *u = &drv[(0x210 + 16 * i) / 4];
                u[0] = (uint32_t)st.ubuf[5][i].addr; u[1] = (uint32_t)(st.ubuf[5][i].addr >> 32); u[2] = (uint32_t)st.ubuf[5][i].size;
                uint32_t *e = &drv[(0x310 + 16 * i) / 4];
                uint64_t a = st.sbuf[5][i].addr, sz = st.sbuf[5][i].size;
                if (__builtin_expect(cw_novr != 0, 0) && a) a = cw_remap_storage(a, &sz);
                e[0] = (uint32_t)a; e[1] = (uint32_t)(a >> 32); e[2] = (uint32_t)sz;
            }
        } else {
            uint32_t base = 0x110 + 0x100 * (stage == 1 ? 4 : 0);
            for (int i = 0; i < 16; i++) {
                uint32_t *e = &drv[(base + 16 * i) / 4];
                uint64_t a = st.sbuf[stage][i].addr, sz = st.sbuf[stage][i].size;
                if (__builtin_expect(cw_novr != 0, 0) && a) a = cw_remap_storage(a, &sz);  // (T-CPU-WRITERS)
                e[0] = (uint32_t)a;
                e[1] = (uint32_t)(a >> 32);
                e[2] = (uint32_t)sz;
            }
        }
        if (g_debug_frame && stage <= 1 && getenv("XCDE_TRACE_CB") && getenv("XCDE_TRACE_CB")[0] == '2') {  // [XCDE] bound storage buffers
            for (int i = 0; i < 16; i++) {
                if (!st.sbuf[stage][i].addr) continue;
                const uint32_t *w = (const uint32_t *)(uintptr_t)st.sbuf[stage][i].addr;
                LOG("[sbuf] pass %d stage %d s%d addr %llx size %llu :", debug_pass_no, stage, i, (unsigned long long)st.sbuf[stage][i].addr, (unsigned long long)st.sbuf[stage][i].size);
                for (int q = 0; q < 12; q++) LOG(" %08x", w[q]);
                LOG("\n");
            }
        }
        VkSpan sp = copy_dedupe(stage == 5 ? DEDUPE_DRV_C : stage == 1 ? DEDUPE_DRV_F : DEDUPE_DRV_V, drv, size, 256);
        if (stage < 2 && __builtin_expect(!cw_novr && !gw_recording && !g_debug_frame, 1)) {
            drv_c[stage].seq = vk_pending_seq();
            drv_c[stage].gen = g_stage_sbuf_gen[stage];
            drv_c[stage].size = size;
            drv_c[stage].span = sp;
        }
        return ubo_span(sp, size);
    }
    if (k == 1) {  // compiler constants stored after the shader code
        NvnShaderStage *ss = &st.program->stages[stage];
        uint64_t size = ss->const_size ? ss->const_size : 16;
        if (size < si->cbuf_size[1]) size = si->cbuf_size[1];
        // [XCDE] #102 crash 1: the bound program's stage had no code (the live object emptied by set_shaders under us)
        // while its translation reads c1: guest_copy(0 + 0) was memcpy from NULL. Zeros, as for an unbound buffer.
        if (!ss->code_addr) {
            if (size > sizeof zeros) size = sizeof zeros;
            return ubo_span(vk_transient_copy(zeros, size, 256), size);
        }
        return ubo_span(guest_copy(ss->code_addr + ss->const_offset, size), size);  // (constant: shared per submission)
    }
    int idx = k - 3;  // cbuf_base
    Range r = (idx >= 0 && idx < 18) ? st.ubuf[stage][idx] : (Range){0, 0};
    uint64_t size = si->cbuf_size[k] ? si->cbuf_size[k] : 256;
    if (!r.addr) return ubo_span(vk_transient_copy(zeros, size, 256), size);
    if ((si->cbuf_dynamic & (1u << k)) && r.size) size = r.size > 0x10000 ? 0x10000 : r.size;
    if (g_debug_frame && getenv("XCDE_TRACE_CB") && getenv("XCDE_TRACE_CB")[0] == '2' && stage == 1 && size >= 16) {  // [XCDE] whole buffer
        const float *f = (const float *)(uintptr_t)r.addr;
        LOG("[cbfull] k %d size %llu (pass %d)\n", k, (unsigned long long)size, debug_pass_no);
        for (uint64_t q = 0; q < (r.size < size ? r.size : size) / 16 && q < 64; q++) LOG("[cbfull]  %2llu: %10.5g %10.5g %10.5g %10.5g\n", (unsigned long long)q, f[q*4], f[q*4+1], f[q*4+2], f[q*4+3]);
    }
    if (stage == 1 && k == 4 && dump_fs_want() && dump_fs_want() == g_cur_fs_hash) {  // [FIX-TEX] the material constants (cb4) of the draws with that fragment shader
        static unsigned cn, shown;
        if ((cn++ < 6 || cn % 200 == 0) && shown < 100) {
            shown++;
            const float *f = (const float *)(uintptr_t)r.addr;
            unsigned nf = (unsigned)((r.size ? (r.size < 64 ? r.size : 64) : 64) / 4);
            LOG("[tex-fix] cb4 draw#%u addr %llx bound %llu used %llu, first %u floats:", cn, (unsigned long long)r.addr, (unsigned long long)r.size, (unsigned long long)size, nf);
            for (unsigned q = 0; q < nf; q++) LOG(" %g", f[q]);
            LOG("%c", 10);
        }
    }
    if (stage == 1 && k == 4) g_mat_blue = 0;
    if (stage == 1 && k == 4 && g_cur_fs_hash && (g_cur_fs_hash == dump_fs_want() || (blue_fix_color() && g_cur_fs_hash == 0x69dc9c67ee198e5dull))) {
        const float *f = (const float *)(uintptr_t)r.addr;
        g_mat_blue = (!r.size || r.size >= 48) && f[8] == 0.0f && f[9] == 0.0f && f[10] == 1.0f;
    }
    // [XCDE] #96 half-res grid (g_hr). Not on indexed buffers (bones, instance arrays): the grid row lives in the
    // per-view block (row 5 in the lighting passes, row 0 in the composite)
    if (g_hr.on && (stage == 0 || (stage == 1 && g_hr.vs_hit)) && !(si->cbuf_dynamic & (1u << k))) {
        uint64_t sz = size < 16 ? 16 : size, have = r.size && r.size < sz ? r.size : sz;
        VkSpan hs = hr_patch(stage, (const void *)(uintptr_t)r.addr, have, sz);
        if (hs.ptr) return ubo_span(hs, sz);
    }
    if (size > r.size && r.size) {
        // [XCDE] T126: the shader may read past the range the game bound. Maxwell returns 0 there; a shorter Vulkan
        // range only promises "some value of the buffer" (robustBufferAccess): leftovers of the transient ring
        // (another port saw garbage loop counts and GPU hangs from this). Copy the bound part, zero the rest.
        VkSpan s = vk_transient(size, 256);
        memcpy(s.ptr, (const void *)(uintptr_t)r.addr, r.size);
        memset((uint8_t *)s.ptr + r.size, 0, size - r.size);
        if (g_mat_blue && blue_fix_color() && r.size >= 48) {  // [FIX-TEX] placeholder blue -> neutral colour (see blue_fix_color)
            float *pf = (float *)s.ptr;
            pf[8] = blue_fix_color()[0]; pf[9] = blue_fix_color()[1]; pf[10] = blue_fix_color()[2];
        }
        return ubo_span(s, size);
    }
    if (size < 16) size = 16;
    // snapshot: later CPU writes must not leak in. Shared by the draws of one submission binding the same range:
    // within a command list nothing writes guest memory (no inline UpdateUniformBuffer: that writes through below
    // and drops the shared copies).
    if (g_debug_frame && getenv("XCDE_TRACE_CB")) { const float *f = (const float *)(uintptr_t)r.addr; LOG("[cb] stage %d k %d addr %llx size %llu : %g %g %g %g\n", stage, k, (unsigned long long)r.addr, (unsigned long long)size, f[0], f[1], f[2], f[3]); }
    if (g_mat_blue && blue_fix_color() && size >= 48) {  // [FIX-TEX] same as above for a range bound at its full size
        VkSpan s2 = vk_transient(size, 256);
        memcpy(s2.ptr, (const void *)(uintptr_t)r.addr, size);
        float *pf = (float *)s2.ptr;
        pf[8] = blue_fix_color()[0]; pf[9] = blue_fix_color()[1]; pf[10] = blue_fix_color()[2];
        return ubo_span(s2, size);
    }
    return ubo_span(guest_copy(r.addr, size), size);
}

// Global memory (shader LDG/STG, maxwell_gmem_base = HEAP_BASE): the guest heap imported as a GPU buffer
// (VK_EXT_external_memory_host), zero-copy like metal.m's g_guest_buffer, so compute results land in guest
// memory. The import pins its pages, so it covers only the heap the game set up (SetHeapSize), made on first use.
// LARECOMP_VK_NO_GMEM=1: no import, reads return zero.
static VkBuffer gmem_buf;
static VkDeviceMemory gmem_mem;
static uint64_t gmem_size;

// [XCDE] XCDE_GMEM_CHECK="<frame>:<hex addr>:<hex size>": at that presented frame, what the GPU reads through the
// heap import vs what the CPU sees there (pages decommitted / recommitted after the import would keep their old copy
// on the GPU side)
void vk_gmem_check(uint64_t frame) {
    static unsigned long long f, a, n;
    static int init;
    if (!init) { init = 1; const char *e = getenv("XCDE_GMEM_CHECK"); if (e) sscanf(e, "%llu:%llx:%llx", &f, &a, &n); }
    if (!f || frame != f || !gmem_buf || a < HEAP_BASE || a + n > HEAP_BASE + gmem_size) return;
    VkSpan out = vk_readback(n);
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkBufferCopy c = {a - HEAP_BASE, out.off, n};
    vkCmdCopyBuffer(cb, gmem_buf, out.buf, 1, &c);
    renderer_flush();
    const uint8_t *g = out.ptr, *m = (const uint8_t *)(uintptr_t)a;
    uint64_t diff = 0, first = ~0ull, pages = 0, last_page = ~0ull;
    for (uint64_t i = 0; i < n; i++)
        if (g[i] != m[i]) { diff++; if (first == ~0ull) first = i; if (i / 4096 != last_page) { pages++; last_page = i / 4096; } }
    LOG("[gmem] frame %llu %llx+%llx: %llu bytes differ in %llu pages (first at +%llx)\n", f, a, n, (unsigned long long)diff,
        (unsigned long long)pages, (unsigned long long)first);
}

// [XCDE] T-LINUX-GTT: scheme adapted from weeping-of-the-empire, fe2345e8,
// MIT (daniel-madrid-07); see third_party/weeping-of-the-empire/LICENSE.
#ifdef __linux__
static bool gmem_import_dma(uint64_t size) {
    uint64_t full_size = 0;
    int source_fd = plat_gpu_heap_fd(HEAP_BASE, size, &full_size);
    if (source_fd < 0) return false;
    if (!g_vk.dmabuf_import) return false;
    PFN_vkGetMemoryFdPropertiesKHR get_properties =
        (PFN_vkGetMemoryFdPropertiesKHR)vkGetDeviceProcAddr(g_vk.dev, "vkGetMemoryFdPropertiesKHR");
    VkMemoryFdPropertiesKHR properties = {.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
    if (!get_properties || get_properties(g_vk.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, source_fd, &properties) != VK_SUCCESS)
        return false;
    VkExternalMemoryBufferCreateInfo external = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    VkBufferCreateInfo buffer_info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &external, .size = full_size,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                 VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT};
    VkBuffer buffer;
    if (vkCreateBuffer(g_vk.dev, &buffer_info, NULL, &buffer) != VK_SUCCESS) return false;
    VkMemoryRequirements requirements;
    vkGetBufferMemoryRequirements(g_vk.dev, buffer, &requirements);
    uint32_t types = properties.memoryTypeBits & requirements.memoryTypeBits;
    int fd = types && requirements.size <= full_size ? dup(source_fd) : -1;
    if (fd < 0) {
        vkDestroyBuffer(g_vk.dev, buffer, NULL);
        return false;
    }
    VkImportMemoryFdInfoKHR imported = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, .fd = fd};
    VkMemoryDedicatedAllocateInfo dedicated = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .pNext = &imported, .buffer = buffer};
    VkMemoryAllocateInfo allocation = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &dedicated,
        .allocationSize = full_size, .memoryTypeIndex = (uint32_t)__builtin_ctz(types)};
    VkDeviceMemory memory;
    VkResult result = vkAllocateMemory(g_vk.dev, &allocation, NULL, &memory);
    if (result != VK_SUCCESS) {
        close(fd);  // a successful Vulkan import owns its duplicate; a failed one does not
        vkDestroyBuffer(g_vk.dev, buffer, NULL);
        return false;
    }
    if (vkBindBufferMemory(g_vk.dev, buffer, memory, 0) != VK_SUCCESS) {
        vkDestroyBuffer(g_vk.dev, buffer, NULL);
        vkFreeMemory(g_vk.dev, memory, NULL);
        return false;
    }
    if (gmem_buf) vk_defer_import(gmem_buf, gmem_mem);  // (T254: submitted work may still use the old one)
    gmem_buf = buffer;
    gmem_mem = memory;
    gmem_size = full_size;
    VkMemoryPropertyFlags flags = g_vk.memory_props.memoryTypes[allocation.memoryTypeIndex].propertyFlags;
    LOG("[vk] guest heap imported by dma-buf: %llu MiB, driver-owned GTT, memory type %u (%s)\n",
        (unsigned long long)(full_size >> 20), allocation.memoryTypeIndex,
        flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ? "device-local" : "system memory");
    return true;
}

bool vk_guest_heap_import(void) { return gmem_import_dma(HEAP_MAX); }
#endif

static bool gmem_import(uint64_t size) {
#ifdef __linux__
    if (gmem_import_dma(size)) return true;
#endif
    PFN_vkGetMemoryHostPointerPropertiesEXT props =
        (PFN_vkGetMemoryHostPointerPropertiesEXT)vkGetDeviceProcAddr(g_vk.dev, "vkGetMemoryHostPointerPropertiesEXT");
    VkMemoryHostPointerPropertiesEXT mp = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (!props || props(g_vk.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, (void *)(uintptr_t)HEAP_BASE, &mp) != VK_SUCCESS ||
        !mp.memoryTypeBits)
        return false;
    VkImportMemoryHostPointerInfoEXT imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                                            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                            .pHostPointer = (void *)(uintptr_t)HEAP_BASE};
    VkExternalMemoryBufferCreateInfo eb = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                           .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &eb, .size = size,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT};
    VkBuffer buf;
    if (vkCreateBuffer(g_vk.dev, &bi, NULL, &buf) != VK_SUCCESS) return false;
    VkMemoryRequirements requirements;
    vkGetBufferMemoryRequirements(g_vk.dev, buf, &requirements);
    uint32_t compatible = mp.memoryTypeBits & requirements.memoryTypeBits;
    VkPhysicalDeviceMemoryProperties memory;
    memory = g_vk.memory_props;
    // CPU changes to imported memory are observed directly: prefer coherent types. [PERF-V5] but do not give up the import when
    // the driver exposes none (V4 took the first compatible type); failing here sends every gmem shader to the whole-heap staging copy.
    uint32_t coherent = compatible;
    for (uint32_t i = 0; i < memory.memoryTypeCount; ++i)
        if (!(memory.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) coherent &= ~(1u << i);
    if (coherent) compatible = coherent;
    else LOG("[vk] guest heap import: no host-coherent memory type, using the first compatible one\n");
    if (!compatible || requirements.size > size) { vkDestroyBuffer(g_vk.dev, buf, NULL); return false; }
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp, .allocationSize = requirements.size,
                               .memoryTypeIndex = (uint32_t)__builtin_ctz(compatible)};
    VkDeviceMemory mem;
    if (vkAllocateMemory(g_vk.dev, &ai, NULL, &mem) != VK_SUCCESS) { vkDestroyBuffer(g_vk.dev, buf, NULL); return false; }
    if (vkBindBufferMemory(g_vk.dev, buf, mem, 0) != VK_SUCCESS) {
        vkDestroyBuffer(g_vk.dev, buf, NULL); vkFreeMemory(g_vk.dev, mem, NULL); return false;
    }
    if (gmem_buf) {  // the heap grew: the old import may still be in use by submitted work
        vk_defer_import(gmem_buf, gmem_mem); // T254: current unsubmitted draws may still refer to it
    }
    gmem_buf = buf;
    gmem_mem = mem;
    gmem_size = size;
    ss.vb_known = 0;
    ss.known &= ~SS_IB;
    cw_on_gmem_grow();
    VkMemoryPropertyFlags flags = memory.memoryTypes[ai.memoryTypeIndex].propertyFlags;
    LOG("[vk] guest heap imported for shader global memory: %llu MB (maxStorageBufferRange %u MB), memory type %u (%s)\n",
        (unsigned long long)(size >> 20), g_vk.props.limits.maxStorageBufferRange >> 20, ai.memoryTypeIndex,
        flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ? "device-local" : "system memory");
    return true;
}

#define CW_SLACK GPU_SNAPSHOT_BYTES  // (the top of the heap import, past the game's heap: 3 frames x 16 MB of snapshots)
static uint64_t gmem_tried;  // heap size the import was last attempted for (gmem_info imports / re-imports)

static VkDescriptorBufferInfo gmem_info(void) {
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_VK_NO_GMEM") != NULL || (!g_vk.host_import && !g_vk.dmabuf_import);  // [XCDE] T-LINUX-GTT
    uint64_t base_want = (kernel_heap_size() + 0xFFFF) & ~0xFFFFull;
    if (base_want > HEAP_MAX) base_want = HEAP_MAX;
    uint64_t want = base_want;
    // [XCDE] Reserve CW_SLACK above the guest heap so hoisted GPU skinning writers (gw_draw) have a snapshot area
    // on host-pointer import platforms (Windows), matching Linux dma-buf (which imports the full HEAP_MAX).
    if (base_want && base_want <= HEAP_MAX - CW_SLACK) want = base_want + CW_SLACK;
    if (xcde_world_upload_active()) want = HEAP_MAX;
    if (!off && want > gmem_size) {
        if (want > base_want) plat_commit(HEAP_BASE + base_want, want - base_want);
        if (!gmem_import(want)) {
            if (want == base_want || base_want <= gmem_size || !gmem_import(base_want)) {
                LOG("[vk] guest heap import failed (%llu MB): using staging for shader global memory\n", (unsigned long long)(base_want >> 20));
                off = 1;
            }
        }
    }
    // [PERF-V5] a descriptor range above maxStorageBufferRange is invalid (Intel HD: 1 GiB): bind the first window only.
    if (gmem_buf) return (VkDescriptorBufferInfo){gmem_buf, 0, gmem_size > g_vk.props.limits.maxStorageBufferRange ? g_vk.props.limits.maxStorageBufferRange : gmem_size};
    static uint32_t zero[1024];
    VkSpan s = vk_transient_copy(zero, sizeof zero, 256);
    return (VkDescriptorBufferInfo){s.buf, s.off, sizeof zero};
}

// [XCDE] T254: correctness-first fallback when host import is absent/fails. Vertex/index
// uploads already use bounded transient copies. Global-memory shaders need a shared heap
// snapshot with write-back, not the old all-zero dummy. Windowed shader addressing for heaps
// larger than maxStorageBufferRange is still required on some Intel/older drivers.
static struct { VkBuffer buf; VmaAllocation mem; uint64_t size, seq; uint32_t generation; VkSpan before; bool used; } gmem_stage;
static VkDescriptorBufferInfo gmem_shader_info(void) {
    VkDescriptorBufferInfo imported = gmem_info();
    uint64_t size = (kernel_heap_size() + 0xFFFF) & ~0xFFFFull;
    if (size > HEAP_MAX) size = HEAP_MAX;
    if (!size || getenv("LARECOMP_VK_NO_GMEM")) return imported; // explicit diagnostic switch
    if (size > g_vk.props.limits.maxStorageBufferRange) {
        // [PERF-V5] was FATAL (the game closed on Intel HD, 1 GiB limit). Windowed addressing is not implemented, so
        // shaders only see the first maxStorageBufferRange bytes of the heap: possible glitches in global-memory effects, but it runs.
        static int warned;
        if (!warned++) LOG("[gmem] heap %llu MiB exceeds maxStorageBufferRange %u MiB on %s: using the first window only\n",
            (unsigned long long)(size >> 20), g_vk.props.limits.maxStorageBufferRange >> 20, g_vk.props.deviceName);
        size = g_vk.props.limits.maxStorageBufferRange & ~0xFFFFull;
    }
    if (gmem_buf) return imported;
    uint64_t seq = vk_pending_seq();
    if (gmem_stage.seq != seq || gmem_stage.generation != gcopy_gen || gmem_stage.size != size) {
        // A fresh buffer avoids changing the snapshot of earlier, still-pending draws.
        if (gmem_stage.buf) vk_defer_buffer(gmem_stage.buf, gmem_stage.mem);
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
            .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &gmem_stage.buf, &gmem_stage.mem, NULL));
        gmem_stage.before = vk_transient_copy((const void *)(uintptr_t)HEAP_BASE, size, 256);
        metric_gmem_upload+=size;
        VkBufferCopy copy = {gmem_stage.before.off, 0, size};
        vkCmdCopyBuffer(vk_upload_cmd(), gmem_stage.before.buf, gmem_stage.buf, 1, &copy);
        gmem_stage.size = size; gmem_stage.seq = seq; gmem_stage.generation = gcopy_gen;
        static int logged;
        if (!logged++) LOG("[gmem] staging fallback: %llu MiB per snapshot; slower than host import\n", (unsigned long long)(size >> 20));
    }
    gmem_stage.used = true;
    return (VkDescriptorBufferInfo){gmem_stage.buf, 0, size};
}
static void gmem_stage_finish(bool stores) {
    if (!gmem_stage.used) return;
    gmem_stage.used = false;
    if (!stores) return;
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkSpan result = vk_readback(gmem_stage.size);
    metric_gmem_readback+=gmem_stage.size;
    VkBufferCopy copy = {0, result.off, gmem_stage.size};
    vkCmdCopyBuffer(cb, gmem_stage.buf, result.buf, 1, &copy);
    renderer_flush(); // copy and host-visibility barrier finish before CPU merge
    xcde_merge_gpu_words((uint32_t *)(uintptr_t)HEAP_BASE, gmem_stage.before.ptr, result.ptr, (size_t)(gmem_stage.size / 4));
    gmem_stage.seq = 0; guest_copy_flush();
}

// Compute dispatches that use global memory: the imported heap is host memory across PCIe on a discrete GPU, and a
// shader storing to it in a loop crawls (the little chain chomps in Madam MeowMeow's house: ~8 ms a frame on a GTX 1660
// Super and on an RTX 3080 Ti alike, which the game then waits for on its fence - 49-53 fps there on the 1660). Before
// such a dispatch its bound storage buffers (sorted, merged) are copied into a device-local buffer, the address table
// (binding GMAP_BUFFER_INDEX) tells the shader (translate.c, GLSL compute) where each range sits, loads and stores
// inside them use that copy, and a shader that stores gets the ranges copied back to the heap right after it (the
// game alternates its buffer sets per frame: the CPU isn't writing them meanwhile). Accesses outside the table use
// the heap as before. LARECOMP_VK_GMEM_FAST=0: no copy (empty table: everything goes to the heap, the old behaviour).
#define GFAST_SIZE (32ull << 20)
static VkBuffer gfast_buf;
static VmaAllocation gfast_mem;
static uint32_t gmap_tab[(GMAP_MAX + 1) * 4];  // this dispatch's table (stage_set copies it into binding 20)
static VkBufferCopy gfast_cp[GMAP_MAX];       // its copies heap -> gfast_buf (reversed after a storing dispatch)
static int gfast_n;

static VkDescriptorBufferInfo gfast_info(void) {
    if (!gfast_buf) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = GFAST_SIZE,
                                 .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                          VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &gfast_buf, &gfast_mem, NULL));
    }
    return (VkDescriptorBufferInfo){gfast_buf, 0, GFAST_SIZE};
}

static void gfast_prepare(VkCommandBuffer cb) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_VK_GMEM_FAST"); on = !e || atoi(e) != 0; }
    memset(gmap_tab, 0, sizeof gmap_tab);
    gfast_n = 0;
    gmem_info();  // (the heap import, made on first use)
    gfast_info();
    if (!on || !gmem_buf) return;
    struct { uint64_t lo, hi; } r[16];
    int n = 0;
    for (int i = 0; i < 16; i++) {  // heap offsets of the bound storage buffers, 256-aligned
        uint64_t a = st.sbuf[5][i].addr, sz = st.sbuf[5][i].size;
        if (!a || !sz || a < HEAP_BASE || a - HEAP_BASE + sz > gmem_size) continue;
        uint64_t lo = (a - HEAP_BASE) & ~255ull, hi = (a - HEAP_BASE + sz + 255) & ~255ull;
        if (hi > gmem_size) hi = gmem_size;
        int k = n++;
        while (k > 0 && r[k - 1].lo > lo) { r[k] = r[k - 1]; k--; }  // (insertion sort by start)
        r[k].lo = lo; r[k].hi = hi;
    }
    int m = 0;
    for (int i = 0; i < n; i++) {  // merge overlapping / nearby ranges (a small gap costs less than another table entry)
        if (m && r[i].lo <= r[m - 1].hi + 4096) { if (r[i].hi > r[m - 1].hi) r[m - 1].hi = r[i].hi; }
        else r[m++] = r[i];
    }
    VkBufferCopy cp[16];
    uint64_t off = 0;
    for (int i = 0; i < m; i++) {
        uint64_t len = r[i].hi - r[i].lo;
        if (m > GMAP_MAX || off + len > GFAST_SIZE) return;  // (too much: the heap as before)
        cp[i] = (VkBufferCopy){r[i].lo, off, len};
        gmap_tab[i * 4 + 0] = (uint32_t)r[i].lo;
        gmap_tab[i * 4 + 1] = (uint32_t)len;
        gmap_tab[i * 4 + 2] = (uint32_t)(off >> 2);
        off += (len + 255) & ~255ull;
    }
    if (!m) return;
    if (getenv("LARECOMP_LOG_GFAST")) {  // (debug) =<shader code address hex>: that shader's first tables
        static int nlog;
        if (st.program->stages[5].code_addr == strtoull(getenv("LARECOMP_LOG_GFAST"), NULL, 16) && nlog++ < 40) {
            LOG("[gfast] cs %llx: %d ranges, %llu KB:", (unsigned long long)st.program->stages[5].code_addr, m, (unsigned long long)(off >> 10));
            for (int i = 0; i < m; i++) LOG(" %llx+%llx", (unsigned long long)(r[i].lo + HEAP_BASE), (unsigned long long)(r[i].hi - r[i].lo));
            LOG("\n");
        }
    }
    vkCmdCopyBuffer(cb, gmem_buf, gfast_buf, (uint32_t)m, cp);
    vk_full_barrier(cb);
    gmap_tab[GMAP_MAX * 4] = (uint32_t)m;
    memcpy(gfast_cp, cp, (size_t)m * sizeof cp[0]);
    gfast_n = m;
}

// After a storing dispatch: its ranges back to the heap (before anything else reads them: draws, the CPU after the fence).
static void gfast_finish(VkCommandBuffer cb) {
    if (!gfast_n) return;
    VkBufferCopy back[GMAP_MAX];
    for (int i = 0; i < gfast_n; i++) back[i] = (VkBufferCopy){gfast_cp[i].dstOffset, gfast_cp[i].srcOffset, gfast_cp[i].size};
    vk_full_barrier(cb);
    vkCmdCopyBuffer(cb, gfast_buf, gmem_buf, (uint32_t)gfast_n, back);
    vk_full_barrier(cb);
    gfast_n = 0;
}

// ---- vertex / index cache
// Reading vertex / index data in place from the imported heap crosses PCIe for every vertex fetched on a discrete GPU
// (outdoors at 3x internal resolution on an RTX 3080 Ti: ~0.7-1.9 ms of GPU a frame; more on PCIe 3.0), and copying it
// per draw instead moves about as much onto the CPU. So each range bound for drawing gets a device-local copy, refreshed
// only where the CPU wrote since (the OS's page write tracking, plat_written_pages, asked at submission: vc_flush): one
// sequential GPU copy of the written pages in the submission's upload buffer (which completes before its draws) instead
// of fetches across the bus. Overlapping ranges are separate entries; the per-page generation keeps them all current.
// Pages the GPU writes itself (a compute dispatch's copy-back, gfast_finish) are never cached: draws over them read the
// heap in place as before, and so does everything when the OS gives no write tracking. LARECOMP_VK_VCACHE=0: off.
#define VC_PAGE 4096ull
#define VC_CHUNK (1ull << 20)         // 1 MiB aligned chunks: overlapping binds share one buffer
#define VC_TAB 8192                   // entries (open addressing)
#define VC_MAX_RANGE (64ull << 20)    // larger bound ranges: read in place
#define VC_BUDGET (768ull << 20)      // device-local bytes kept; the least recently used go first
typedef struct { uint64_t lo, hi, used_seq; uint32_t gen, epoch; VkBuffer buf; VmaAllocation mem; bool gpu, logged; } VcEnt;
static VcEnt vc_tab[VC_TAB];
static uint32_t vc_pend[VC_TAB];  // entries the pending submission draws from (vc_flush brings them up to date)
static int vc_npend;
static uint32_t *vc_page_gen;  // per heap page: the generation of its last CPU write seen (vc_gen when observed)
static uint8_t *vc_page_gpu;   // per heap page: written by the GPU
static uint32_t vc_gen = 1, vc_epoch = 1;  // (epoch: bumped when pages turn GPU-written: entries check again)
static uint64_t vc_bytes;
static double vc_bytes_mb(void) { return vc_bytes / 1048576.0; }
#define VC_DEAD 1024
static struct { VkBuffer b; VmaAllocation m; uint64_t seq; } vc_dead[VC_DEAD];
static int vc_ndead;
static int vc_on = -1;
int vk_vcache_state(void) { return vc_on; }  // -1 not decided yet, 0 off, 1 on (objects.c frame lag)
// [XCDE] T-FRAME-LAG: objects.c latches "one frame in flight" here once nvnSyncWait decides it. It matters to the vertex
// cache: the cache keeps vertex / index data safe for a frame the GPU has not finished only because the GPU reads the
// cache's device-local copies. Those copies are refreshed in the submission, and a copy recorded from guest memory runs
// when the GPU gets to it - with the GPU a frame behind, that is after the game rewrote those pages with the next
// frame's data. The draws then read another frame's contents: effect / particle streams change entirely between frames,
// so they draw as huge stretched quads (the beams and glows in a battle). vc_flush stages written pages through host
// memory at submit time instead when this is on; with the frame wait intact the direct copy is already ordered.
static _Atomic bool vc_lag;
void vk_set_frame_lag(bool on) { atomic_store(&vc_lag, on); }
// XCDE_VC_STAGE=0: record the refresh from guest memory as before (with the GPU a frame behind that copy can run after
// the game rewrote the pages: the reference way to reproduce the stretched effect / glow corruption for an A/B).
static bool vc_stage_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("XCDE_VC_STAGE"); on = !(e && *e == '0'); }
    return on;
}
// (profiler: draws served / read in place, bytes refreshed, write tracking queries, written pages seen, query time)
uint64_t prof_vc_hits, prof_vc_bypass, prof_vc_copied, prof_vc_queries, prof_vc_scan_pages, prof_vc_scan_ns;
uint64_t prof_vc_new_bytes, prof_vc_dirty_bytes, prof_vc_evicts, prof_vc_fb256;

static void vc_free_dead(bool all) {
    uint64_t done = vk_completed_seq();
    int k = 0;
    bool freed = false;
    for (int i = 0; i < vc_ndead; i++) {
        if (!all && vc_dead[i].seq > done) { vc_dead[k++] = vc_dead[i]; continue; }
        vmaDestroyBuffer(g_vk.vma, vc_dead[i].b, vc_dead[i].m);
        freed = true;
    }
    vc_ndead = k;
    if (freed) { ss.vb_known = 0; ss.known &= ~SS_IB; }
}

static bool vc_drop(VcEnt *e) {  // (freed once the submissions that may read it are done)
    if (vc_ndead == VC_DEAD) { vk_wait_seq(vk_pending_seq() - 1); vc_free_dead(false); }
    if (vc_ndead == VC_DEAD) return false;  // (all read by the pending submission: keep it)
    vc_dead[vc_ndead].b = e->buf; vc_dead[vc_ndead].m = e->mem; vc_dead[vc_ndead++].seq = e->used_seq;
    vc_bytes -= e->hi - e->lo;
    prof_vc_evicts++;
    memset(e, 0, sizeof *e);
    return true;
}

// The page tables (vc_page_gen / vc_page_gpu) exist whenever the OS gives write tracking: the vertex cache and the
// texture upload checks (vk_pages_changed) share them. Each write tracking query resets the OS bits, so every query
// stamps the pages it saw written with a new generation, and each user compares against the generation it last saw.
static int pt_state = -1;  // 1: tracking, 0: none
static bool pt_init_for(bool geometry) {
#ifdef __linux__
    // [XCDE] GitHub #233 / #261: Linux write-watch uses mprotect(PROT_READ) + SIGSEGV on HEAP_BASE.
    // On userptr host-imported heaps it causes VK_ERROR_DEVICE_LOST (-EPERM in hmm_range_fault), and on
    // dma-buf GTT heaps (e.g. RADV) mprotecting scattered 4 KB ranges as the camera moves shatters the
    // 3.3 GB mapping into thousands of VMAs, causing mmap_lock + TLB shootdown stutters and a permanent
    // CPU-bound FPS drop (140 -> 90 fps). Default tracking is scoped to the
    // geometry arena on a driver-owned heap. The other caches keep their opt-in.
    const char *ww_env = getenv("XCDE_LINUX_WRITE_WATCH");
    if (!(ww_env && atoi(ww_env) > 0)) {
        uint64_t heap_size;
        if (!geometry || ww_env || !gmem_size || plat_gpu_heap_fd(HEAP_BASE, gmem_size, &heap_size) < 0)
            return false;
    }
#else
    (void)geometry;
#endif
    if (pt_state >= 0) return pt_state;
    uint64_t pg = VC_PAGE, one;
    int n = plat_written_pages(HEAP_BASE, VC_PAGE, &one, 1, &pg);  // (is there write tracking?)
    pt_state = n >= 0 && pg == VC_PAGE;
    if (!pt_state) { LOG("[vk] no page write tracking (%d, page %llu)\n", n, (unsigned long long)pg); return false; }
    vc_page_gen = calloc(HEAP_MAX / VC_PAGE, sizeof *vc_page_gen);
    vc_page_gpu = calloc(HEAP_MAX / VC_PAGE, 1);
    if (!vc_page_gen || !vc_page_gpu) {
        free(vc_page_gen);
        free(vc_page_gpu);
        vc_page_gen = NULL;
        vc_page_gpu = NULL;
        pt_state = 0;
        return false;
    }
    vc_page_gen[0] = ++vc_gen;  // (the probe took page 0's tracking)
    return true;
}

static bool pt_init(void) { return pt_init_for(false); }

// Texture upload checks (textures.c): may guest memory [addr, addr + size) have changed since generation `since`?
// 0: no CPU write since, 1: written, -1: unknown (no tracking, outside the heap, or pages the GPU writes).
// *now: the generation to pass next time.
static int pages_changed(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now, bool geometry) {
    if (!size || addr < HEAP_BASE || addr - HEAP_BASE + size > HEAP_MAX || !pt_init_for(geometry)) return -1;
    uint64_t lo = (addr - HEAP_BASE) & ~(VC_PAGE - 1), hi = (addr - HEAP_BASE + size + VC_PAGE - 1) & ~(VC_PAGE - 1);
#ifdef __linux__
    // Bound the number of protected pages on the default path so scene changes
    // cannot fragment the entire GTT mapping.
    static uint32_t geometry_pages;
    uint32_t new_pages = 0;
    bool limited = geometry && !getenv("XCDE_LINUX_WRITE_WATCH");
    if (limited) {
        for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) new_pages += vc_page_gen[p] == 0;
        if (new_pages > 4096 - geometry_pages) return -1;
    }
#endif
    static uint64_t pages[4096];
    uint64_t pg = VC_PAGE;
    int n = plat_written_pages(HEAP_BASE + lo, hi - lo, pages, 4096, &pg);
    if (n < 0) return -1;
#ifdef __linux__
    if (limited) geometry_pages += new_pages;
#endif
    uint32_t g = ++vc_gen;
    if (n >= 4096) for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) vc_page_gen[p] = g;
    else for (int k = 0; k < n; k++) vc_page_gen[(pages[k] - HEAP_BASE) / VC_PAGE] = g;
    *now = g;
    int changed = 0;
    for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) {
        if (vc_page_gpu[p]) return -1;
        if (vc_page_gen[p] > since) changed = 1;
    }
    return changed;
}

int vk_pages_changed(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now) {
    return pages_changed(addr, size, since, now, false);
}

// Heap pages [lo, hi) (offsets) written by the GPU: never cached from now on.
static void vc_mark_gpu(uint64_t lo, uint64_t hi) {
    if (!pt_init()) return;
    { static int nl; if (getenv("XCDE_TRACE_VC") && nl < 40 && !vc_page_gpu[lo / VC_PAGE]) { nl++; LOG("[vc] GPU writes %llx..%llx\n", (unsigned long long)(lo + HEAP_BASE), (unsigned long long)(hi + HEAP_BASE)); } }
    bool changed = false;
    for (uint64_t p = lo / VC_PAGE; p < (hi + VC_PAGE - 1) / VC_PAGE && p < HEAP_MAX / VC_PAGE; p++)
        if (!vc_page_gpu[p]) { vc_page_gpu[p] = 2; changed = true; }
    // [XCDE] perf: only when a page newly turned GPU-written (every grass / skinning writer draw re-marks the same
    // scratch pages: each bump made every cache entry rescan its pages, up to 16,384 of them, on its next lookup)
    if (changed) vc_epoch++;
}

// A storing shader (stage 0 / 1 / 5) may write any of its bound storage buffers.
static void vc_mark_sbufs(int stage) {
    for (int i = 0; i < 16; i++) {
        uint64_t a = st.sbuf[stage][i].addr, sz = st.sbuf[stage][i].size;
        if (a >= HEAP_BASE && sz && a - HEAP_BASE < HEAP_MAX) vc_mark_gpu(a - HEAP_BASE, a - HEAP_BASE + sz);
    }
}

bool backend_async(void);
static bool vcache_lookup(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    if (vc_on < 0) {
        const char *e = getenv("LARECOMP_VK_VCACHE");
        vc_on = !e || atoi(e) != 0;
        // [XCDE] T169: off by default on integrated GPUs. The cache exists to keep vertex fetches off the PCIe bus; an
        // integrated GPU reads the imported heap from the same RAM, so the device-local copies would only take up to
        // 768 MB of that RAM (measured on the dev PC: process private 5.6 GB without the cache, 6.2 GB and still growing
        // with it) plus a copy per written page. On the dGPU it matters: GPU busy 4.0 ms a frame with it, 9.8 without.
        if (!e && g_vk.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) {
            vc_on = 0;
            LOG("[vk] vertex cache off: integrated GPU (LARECOMP_VK_VCACHE=1 turns it on)\n");
        }
        // [XCDE] T119: off in the deterministic mode (T029): with it, two runs differ in ~7 % of the intro movie's
        // frames (shifted by a frame); without it 99.9 % match. Why its refresh varies between runs: T121.
        if (diag_deterministic() && !(e && atoi(e) != 0)) vc_on = 0;
        if (vc_on && !pt_init()) {
            LOG("[vk] vertex cache off: no page write tracking\n");
            vc_on = 0;
        }
    }
    if (!vc_on || !gmem_buf || size > VC_MAX_RANGE) return false;
    uint64_t req_lo = (addr - HEAP_BASE) & ~(VC_PAGE - 1), req_hi = (addr - HEAP_BASE + size + VC_PAGE - 1) & ~(VC_PAGE - 1);
    if (req_hi > gmem_size) return false;
    static int vc_chunk = -1;
    if (vc_chunk < 0) { const char *e = getenv("XCDE_VC_CHUNK"); vc_chunk = !e || atoi(e) != 0; }
    uint64_t lo = req_lo, hi = req_hi;
    if (vc_chunk) {
        uint64_t clo = req_lo & ~(VC_CHUNK - 1), chi = clo + VC_CHUNK;
        if (chi > gmem_size) chi = gmem_size;
        if (req_hi <= chi) { lo = clo; hi = chi; }
    }
    uint64_t pend = vk_pending_seq();
    uint64_t h = (lo * 0x9E3779B97F4A7C15ull) ^ (hi * 0xC2B2AE3D27D4EB4Full);
    uint32_t slot = (uint32_t)(h ^ (h >> 32)) & (VC_TAB - 1), free_slot = ~0u, old_slot = ~0u;
    VcEnt *e = NULL;
    for (int probe = 0; probe < 16; probe++, slot = (slot + 1) & (VC_TAB - 1)) {
        VcEnt *c = &vc_tab[slot];
        if (c->buf && c->lo == lo && c->hi == hi) { e = c; break; }
        if (!c->buf && free_slot == ~0u) free_slot = slot;
        if (c->buf && c->used_seq < pend && (old_slot == ~0u || c->used_seq < vc_tab[old_slot].used_seq)) old_slot = slot;
    }
    if (!e) {  // a new range: its own device-local buffer (gen 0: copied whole at the submission)
        if (vc_npend == VC_TAB) return false;
        if (vc_ndead) vc_free_dead(false);
        uint64_t evict_lim = backend_async() ? vk_completed_seq() + 1 : pend;
        if (free_slot == ~0u) {
            uint32_t ps = (uint32_t)(h ^ (h >> 32)) & (VC_TAB - 1);
            old_slot = ~0u;
            for (int probe = 0; probe < 16; probe++, ps = (ps + 1) & (VC_TAB - 1)) {
                VcEnt *c = &vc_tab[ps];
                if (c->buf && c->used_seq < evict_lim && (old_slot == ~0u || c->used_seq < vc_tab[old_slot].used_seq)) old_slot = ps;
            }
            if (old_slot == ~0u || !vc_drop(&vc_tab[old_slot])) return false;
            free_slot = old_slot;
        }
        while (vc_bytes + (hi - lo) > VC_BUDGET) {  // over budget: the least recently used entry goes
            int lru = -1;
            for (int i = 0; i < VC_TAB; i++)
                if (vc_tab[i].buf && vc_tab[i].used_seq < evict_lim && (lru < 0 || vc_tab[i].used_seq < vc_tab[lru].used_seq)) lru = i;
            if (lru < 0 || !vc_drop(&vc_tab[lru])) return false;
        }
        e = &vc_tab[free_slot];
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = hi - lo,
                                 .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &e->buf, &e->mem, NULL) != VK_SUCCESS) { memset(e, 0, sizeof *e); return false; }
        e->lo = lo; e->hi = hi;
        vc_bytes += hi - lo;
    }
    if (e->epoch != vc_epoch) {  // (pages turned GPU-written since: is this range one of them?)
        e->gpu = false;
        for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE && !e->gpu; p++) e->gpu = vc_page_gpu[p];
        e->epoch = vc_epoch;
    }
    if (e->gpu) {
        bool req_gpu = false;
        for (uint64_t p = req_lo / VC_PAGE; p < req_hi / VC_PAGE && !req_gpu; p++) req_gpu = vc_page_gpu[p];
        if (req_gpu) {
            prof_vc_bypass++;
            static int nl;  // XCDE_TRACE_VC=1: ranges the cache refuses because the GPU writes (part of) them
            static int tvc = -1;  // ([XCDE] perf: bypasses happen on every grass draw; getenv is slow)
            if (tvc < 0) tvc = getenv("XCDE_TRACE_VC") != NULL;
            if (tvc && nl < 40 && !e->logged) { nl++; e->logged = true; LOG("[vc] bypass %llx..%llx (GPU-written pages)\n", (unsigned long long)(req_lo + HEAP_BASE), (unsigned long long)(req_hi + HEAP_BASE)); }
            return false;
        }
    }
    if (e->used_seq != pend) {  // first use in this submission: brought up to date by vc_flush before it runs
        e->used_seq = pend;
        vc_pend[vc_npend++] = (uint32_t)(e - vc_tab);
    }
    prof_vc_hits++;
    *buf = e->buf;
    *off = addr - HEAP_BASE - lo;
    return true;
}

static int vc_pend_cmp(const void *a, const void *b) {
    uint64_t x = vc_tab[*(const uint32_t *)a].lo, y = vc_tab[*(const uint32_t *)b].lo;
    return x < y ? -1 : x > y;
}

// At submission (vk_submit_extra, before the upload buffer closes): the pages the CPU wrote in the ranges this
// submission draws from - one write tracking query per run of nearby ranges (a query costs about as much as scanning
// ~64 pages: ranges closer than that share one) - and their copies into the cache, ahead of the draws.
void vc_flush(void) {
    if (!vc_npend) return;
    qsort(vc_pend, (size_t)vc_npend, sizeof vc_pend[0], vc_pend_cmp);
    uint32_t g = ++vc_gen;
    static uint64_t pages[4096];
    uint64_t t0 = SDL_GetTicksNS();
    for (int i = 0; i < vc_npend;) {
        uint64_t lo = vc_tab[vc_pend[i]].lo, hi = vc_tab[vc_pend[i]].hi;
        int j = i + 1;
#ifdef __linux__
        // [XCDE] Issue #261: Linux write-watch mprotect(PROT_READ)s every page in [lo, hi); coalescing across
        // 256 KB gaps write-protects unrelated active guest heap pages and triggers SIGSEGV/TLB shootdown storms.
        const uint64_t coalesce_gap = 0;
#else
        const uint64_t coalesce_gap = 64 * VC_PAGE;
#endif
        for (; j < vc_npend && vc_tab[vc_pend[j]].lo <= hi + coalesce_gap; j++)
            if (vc_tab[vc_pend[j]].hi > hi) hi = vc_tab[vc_pend[j]].hi;
        uint64_t pg = VC_PAGE;
        int n = plat_written_pages(HEAP_BASE + lo, hi - lo, pages, 4096, &pg);
        prof_vc_queries++;
        if (n < 0 || n >= 4096) for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) vc_page_gen[p] = g;  // (all)
        else for (int k = 0; k < n; k++) vc_page_gen[(pages[k] - HEAP_BASE) / VC_PAGE] = g;
        if (n > 0) prof_vc_scan_pages += (uint64_t)n;
        i = j;
    }
    prof_vc_scan_ns += SDL_GetTicksNS() - t0;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    bool stage = atomic_load(&vc_lag) && vc_stage_on();
    for (int i = 0; i < vc_npend; i++) {
        VcEnt *e = &vc_tab[vc_pend[i]];
        VkBufferCopy cp[256];
        int nc = 0;
        for (uint64_t p = e->lo / VC_PAGE; p < e->hi / VC_PAGE; p++) {
            bool newly_gpu = vc_page_gpu && vc_page_gpu[p] == 2;
            if (vc_page_gpu && vc_page_gpu[p] == 1) continue;
            if (newly_gpu) vc_page_gpu[p] = 1;
            if (e->gen && vc_page_gen[p] <= e->gen) continue;
            uint64_t o = p * VC_PAGE;
            if (nc && cp[nc - 1].srcOffset + cp[nc - 1].size == o) { cp[nc - 1].size += VC_PAGE; continue; }
            if (nc == 256) {
                if (!cb) cb = vk_upload_cmd();
                if (stage) {
                    uint64_t total = 0, at = 0;
                    for (int k = 0; k < nc; k++) total += cp[k].size;
                    VkSpan st_ = vk_transient(total, 16);
                    for (int k = 0; k < nc; k++) {
                        memcpy((uint8_t *)st_.ptr + at, (const void *)(uintptr_t)(HEAP_BASE + cp[k].srcOffset), cp[k].size);
                        cp[k].srcOffset = st_.off + at;
                        at += cp[k].size;
                    }
                    vkCmdCopyBuffer(cb, st_.buf, e->buf, (uint32_t)nc, cp);
                } else {
                    vkCmdCopyBuffer(cb, gmem_buf, e->buf, (uint32_t)nc, cp);
                }
                for (int k = 0; k < nc; k++) {
                    prof_vc_copied += cp[k].size;
                    if (!e->gen) prof_vc_new_bytes += cp[k].size;
                    else prof_vc_dirty_bytes += cp[k].size;
                }
                prof_vc_fb256++;
                nc = 0;
            }
            cp[nc++] = (VkBufferCopy){o, o - e->lo, VC_PAGE};
        }
        if (nc) {
            if (!cb) cb = vk_upload_cmd();
            if (stage) {
                uint64_t total = 0, at = 0;
                for (int k = 0; k < nc; k++) total += cp[k].size;
                VkSpan st_ = vk_transient(total, 16);
                for (int k = 0; k < nc; k++) {
                    memcpy((uint8_t *)st_.ptr + at, (const void *)(uintptr_t)(HEAP_BASE + cp[k].srcOffset), cp[k].size);
                    cp[k].srcOffset = st_.off + at;
                    at += cp[k].size;
                }
                vkCmdCopyBuffer(cb, st_.buf, e->buf, (uint32_t)nc, cp);
            } else {
                vkCmdCopyBuffer(cb, gmem_buf, e->buf, (uint32_t)nc, cp);
            }
            for (int k = 0; k < nc; k++) {
                prof_vc_copied += cp[k].size;
                if (!e->gen) prof_vc_new_bytes += cp[k].size;
                else prof_vc_dirty_bytes += cp[k].size;
            }
        }
        e->gen = g;
    }
    vc_npend = 0;
}

// Vertex / index data from the imported guest heap (renderer.m bind_guest reads g_guest_buffer the same way): the
// device-local cache above, else read in place - no per-draw copy, no index scan for the copy size. The game fences its
// CPU writes as on the Switch. Falls back to copies outside the heap or without the import; LARECOMP_VK_COPY_VERTICES=1
// forces copies.
static void audit(const char *fmt, ...);
static uint64_t audit_vs(void);
static uint64_t audit_fs(void);
// [XCDE] T175 redo: device-local mirrors of the transform-feedback buffers. XCDE's grass is drawn from instance data
// that a "writer" point draw captures with transform feedback into a scratch buffer in the guest heap; the heap is host
// memory imported into Vulkan, so every grass vertex fetched its instance data over PCIe (the depth prepass and colour
// pass of the grass: 6.8 of 13.4 ms a frame at 4K in the heavy meadow view on the RTX GPU). Now after each writer
// draw the bytes it captured are copied once into a device-local mirror of that buffer, and vertex / index fetches in
// the buffer's range read the mirror. The heap keeps the data too (shader loads, the CPU see it as before); a mirror is
// filled whole when created. Discrete GPUs only (an iGPU reads the heap from its own memory). XCDE_XFB_SHADOW=0: off.
// [XCDE] T197: ranges written by storing shaders (the vertex-stage skinning / cloth writers, compute) that draws then
// read as vertex data get the same mirrors: an in-place read of a GPU-written range is noted, and from the next storing
// draw / dispatch that binds it on, each such store refreshes the mirror whole after the draw. XCDE_STORE_SHADOW=0: off.
// [XCDE] issue #25 (diagnostics): mirrors only go away when a newer mirror overlaps them, and at NXSH live mirrors a
// new writer gets none (its readers fetch over PCIe). The counters below put both in the log - how many were made,
// retired by an overlap, and refused because the table was full, with the live count - to see whether long sessions
// reach the limit. (An ageing / eviction pass was tried and churned buffers: stutters on the tester's RTX 4060.)
typedef struct {
    uint64_t base, size; VkBuffer buf; VmaAllocation mem; bool sb;
    uint32_t gen;  // [XCDE] vc_gen when last refreshed from GPU (used to retire CPU-overwritten mirrors)
    // [XCDE] Phase 2B (XCDE_XSH_LAZY=1): the writer pass left [dirty_lo, dirty_hi) unrefreshed; vk_end_pass copies it.
    bool dirty; uint64_t dirty_lo, dirty_hi;
} XfbShadow;
#define NXSH 64
static XfbShadow xsh[NXSH];
static int nxsh, nxsh_peak;
static uint64_t xsh_n_made, xsh_n_retired, xsh_n_refused;  // (the log shows them at powers of two)
static void xsh_count(uint64_t *c, const char *what) {
    if (nxsh > nxsh_peak) nxsh_peak = nxsh;
    if ((++*c & (*c - 1)) == 0)
        LOG("[vk] mirrors %s: %llu (live %d, peak %d; made %llu, retired %llu, refused %llu)\n", what, (unsigned long long)*c,
            nxsh, nxsh_peak, (unsigned long long)xsh_n_made, (unsigned long long)xsh_n_retired, (unsigned long long)xsh_n_refused);
}
// [XCDE] Small recycling pool for retired XFB/store mirror buffers (avoids per-frame VMA alloc/free churn
// when hoisted skinning and transform feedback alternate on the same scratch arena).
#define XSH_POOL 8
static struct { VkBuffer buf; VmaAllocation mem; uint64_t size, seq; } xsh_pool[XSH_POOL];
static int xsh_npool;

static void xsh_drop(int k) {  // (its buffer freed or recycled once the submissions that may read it are done)
    XfbShadow *o = &xsh[k];
    uint64_t seq = vk_pending_seq();
    if (xsh_npool < XSH_POOL) {
        xsh_pool[xsh_npool++] = (typeof(xsh_pool[0])){o->buf, o->mem, o->size, seq};
    } else {
        if (vc_ndead == VC_DEAD) { vk_wait_seq(seq - 1); vc_free_dead(false); }
        if (vc_ndead < VC_DEAD) { vc_dead[vc_ndead].b = o->buf; vc_dead[vc_ndead].m = o->mem; vc_dead[vc_ndead++].seq = seq; }
    }
    xsh[k] = xsh[--nxsh];
    ss.vb_known = 0;
    ss.known &= ~SS_IB;
}
static bool xsh_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("XCDE_XFB_SHADOW");
        on = !(e && *e == '0') && (e ? true : g_vk.props.deviceType != VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU);
    }
    return on;
}
static uint64_t xsh_cpu_check_frame = ~0ull;
static void xsh_sync_cpu_gen(XfbShadow *s) {
    if (pt_state != 1 || !s || !s->size || s->base < HEAP_BASE || s->base - HEAP_BASE + s->size > HEAP_MAX) {
        if (s) s->gen = vc_gen;
        return;
    }
    uint64_t lo = (s->base - HEAP_BASE) & ~(VC_PAGE - 1);
    uint64_t hi = (s->base - HEAP_BASE + s->size + VC_PAGE - 1) & ~(VC_PAGE - 1);
    if (hi > HEAP_MAX) hi = HEAP_MAX;
    static uint64_t pages[4096];
    uint64_t pg = VC_PAGE;
    int n = plat_written_pages(HEAP_BASE + lo, hi - lo, pages, 4096, &pg);
    uint32_t g = ++vc_gen;
    if (n < 0 || n >= 4096) {
        for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) vc_page_gen[p] = g;
    } else {
        for (int i = 0; i < n; i++) vc_page_gen[(pages[i] - HEAP_BASE) / VC_PAGE] = g;
    }
    s->gen = g;
}
static void xsh_retire_cpu_written(void) {
    if (pt_state != 1 || !nxsh) return;
    uint64_t f = renderer_present_count();
    if (f == xsh_cpu_check_frame) return;
    xsh_cpu_check_frame = f;
    static uint64_t pages[4096];
    for (int k = 0; k < nxsh;) {
        XfbShadow *s = &xsh[k];
        if (!s->size || s->base < HEAP_BASE || s->base - HEAP_BASE + s->size > HEAP_MAX) { k++; continue; }
        uint64_t lo = (s->base - HEAP_BASE) & ~(VC_PAGE - 1);
        uint64_t hi = (s->base - HEAP_BASE + s->size + VC_PAGE - 1) & ~(VC_PAGE - 1);
        if (hi > HEAP_MAX) hi = HEAP_MAX;
        uint64_t pg = VC_PAGE;
        int n = plat_written_pages(HEAP_BASE + lo, hi - lo, pages, 4096, &pg);
        uint32_t g = ++vc_gen;
        if (n < 0 || n >= 4096) {
            for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) vc_page_gen[p] = g;
        } else {
            for (int i = 0; i < n; i++) vc_page_gen[(pages[i] - HEAP_BASE) / VC_PAGE] = g;
        }
        bool cpu_dirty = false;
        for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) {
            if (vc_page_gen[p] > s->gen) { cpu_dirty = true; break; }
        }
        if (cpu_dirty) {
            static int nlog;
            if (nlog++ < 20) LOG("[vk] mirror %llx +%llu retired (CPU overwrote pages)\n",
                                 (unsigned long long)s->base, (unsigned long long)s->size);
            xsh_drop(k);
            xsh_count(&xsh_n_retired, "retired (CPU write)");
            continue;
        }
        k++;
    }
}
static XfbShadow *xsh_find(uint64_t a, uint64_t n) {
    (void)n;  // (streams are bound with the buffer's whole size from an offset: past its end - the binding is clamped)
    if (__builtin_expect(pt_state == 1 && nxsh != 0 && xsh_cpu_check_frame != renderer_present_count(), 0))
        xsh_retire_cpu_written();
    for (int i = 0; i < nxsh; i++) if (a >= xsh[i].base && a < xsh[i].base + xsh[i].size) return &xsh[i];
    return NULL;
}
static void xsh_copy(XfbShadow *s, VkCommandBuffer cb, uint64_t at, uint64_t n) {  // (outside a render pass)
    if (g_gpuprof_frame) {
        // Optional: split mirror barriers and transfers out of the preceding draw's timing.
        static int profile_copies = -1;
        if (profile_copies < 0) {
            const char *e = getenv("XCDE_GPUPROF_XFB");
            profile_copies = e && atoi(e) != 0;
        }
        if (profile_copies) gp_mark(cb, "guest-memory mirror copy (%llu bytes)", (unsigned long long)n);
    }
    if (copy_barrier_full()) {
        vk_full_barrier(cb);  // (the writer's stores done; earlier readers of the mirror done)
        VkBufferCopy c = {at - HEAP_BASE, at - s->base, n};
        vkCmdCopyBuffer(cb, gmem_buf, s->buf, 1, &c);
        vk_full_barrier(cb);  // (the next readers see it)
        return;
    }
    VkBufferMemoryBarrier2 pre[2] = {
        {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
         .srcStageMask = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_GEOMETRY_SHADER_BIT |
                         VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
                         VK_PIPELINE_STAGE_2_TRANSFER_BIT,
         .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
         .dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
         .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .buffer = gmem_buf, .offset = at - HEAP_BASE, .size = n},
        {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
         .srcStageMask = VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT | VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT |
                         VK_PIPELINE_STAGE_2_TRANSFER_BIT,
         .srcAccessMask = VK_ACCESS_2_INDEX_READ_BIT | VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT |
                          VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
         .dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
         .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .buffer = s->buf, .offset = at - s->base, .size = n}
    };
    VkDependencyInfo dpre = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .bufferMemoryBarrierCount = 2, .pBufferMemoryBarriers = pre};
    vkCmdPipelineBarrier2(cb, &dpre);
    VkBufferCopy c = {at - HEAP_BASE, at - s->base, n};
    vkCmdCopyBuffer(cb, gmem_buf, s->buf, 1, &c);
    mem_rd |= VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    VkBufferMemoryBarrier2 post = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
        .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT | VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT |
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT,
        .dstAccessMask = VK_ACCESS_2_INDEX_READ_BIT | VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT |
                         VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = s->buf, .offset = at - s->base, .size = n
    };
    VkDependencyInfo dpost = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &post};
    vkCmdPipelineBarrier2(cb, &dpost);
}
static void xsh_retire_overlaps(uint64_t a, uint64_t sz);
// after a transform-feedback writer draw (its pass ended): [at, at + n) of the buffer [base, base + size) was written.
// Returns the mirror when this call made it (NULL: it existed, or none could be made).
static XfbShadow *xsh_written(uint64_t base, uint64_t size, uint64_t at, uint64_t n) {
    if (!xsh_on() || !gmem_buf || !n || base < HEAP_BASE || base + size > HEAP_BASE + gmem_size) return NULL;
    XfbShadow *s = NULL;
    for (int i = 0; i < nxsh; i++) if (xsh[i].base == base && xsh[i].size == size) { s = &xsh[i]; break; }
    if (!s) {
        // Reuse an existing enclosing mirror instead of retiring it for a smaller subrange write.
        for (int i = 0; i < nxsh; i++)
            if (base >= xsh[i].base && base + size <= xsh[i].base + xsh[i].size) { s = &xsh[i]; break; }
    }
    VkCommandBuffer cb = vk_cmd();
    if (!s) {
        xsh_retire_overlaps(base, size);  // [XCDE] T205 (redo): a transform-feedback mirror too (see xsh_retire_overlaps)
        if (nxsh == NXSH) {  // [XCDE] issue #25 (diagnostics): this writer gets no mirror - its readers use the heap
            static int nl;
            if (nl++ < 20) LOG("[vk] mirror %llx +%llu refused: table full (%d)\n", (unsigned long long)base, (unsigned long long)size, NXSH);
            xsh_count(&xsh_n_refused, "refused (table full)");
            return NULL;
        }
        s = &xsh[nxsh];
        memset(s, 0, sizeof *s);  // (the slot may hold a dropped mirror's fields: sb)
        bool reused = false;
        uint64_t done = vk_completed_seq();
        for (int i = 0; i < xsh_npool; i++) {
            if (xsh_pool[i].size == size && xsh_pool[i].seq <= done) {
                s->buf = xsh_pool[i].buf;
                s->mem = xsh_pool[i].mem;
                xsh_pool[i] = xsh_pool[--xsh_npool];
                reused = true;
                break;
            }
        }
        if (!reused) {
            VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                                     .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
            VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
            if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &s->buf, &s->mem, NULL) != VK_SUCCESS) return NULL;
        }
        s->base = base; s->size = size;
        xsh_sync_cpu_gen(s);
        nxsh++;
        xsh_copy(s, cb, base, size);  // (whole: already includes [at, at + n) written to gmem_buf)
        if (!reused) {
            static int nlog;
            if (nlog++ < 20) LOG("[vk] transform feedback mirror %llx +%llu in device memory\n", (unsigned long long)base, (unsigned long long)size);
            xsh_count(&xsh_n_made, "made");
        }
        return s;
    }
    if (at + n > base + size) n = base + size - at;
    s->gen = vc_gen;
    xsh_copy(s, cb, at, n);
    return NULL;
}

static uint64_t xsh_want[32];  // (T197) ring of addresses of in-place vertex reads of GPU-written pages
static int nwant, xsh_want_next;
static bool xsh_store_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("XCDE_STORE_SHADOW"); on = !(e && *e == '0') && xsh_on(); }
    return on;
}
// after a storing draw (its pass ended) or dispatch: refresh / make the mirrors of the stage's storage buffers
// [XCDE] T205: the writers rebind the same scratch memory with other sizes / offsets as scenes change (the user's
// log: 7265f2ef00 +40224, then 7265f2ef00 +81632). The older mirror over it was no longer refreshed but still
// matched lookups first: draws read stale data, and the binding clamped to its end left the vertices past it reading
// out of bounds - characters' faces drawn as vertical strips in cutscenes. A new store mirror now retires every
// store mirror it overlaps (its buffer freed once the submissions that may read it are done).
// [XCDE] T205 redo (2026-10-21, the user's Fallen Arm shot: Shulk's face as strips again): any new mirror - store or
// transform feedback - retires every mirror of either kind it overlaps. The user's log had a new mirror 7265f79c00
// +61248 over two older ones (7265f7c000 +288, 7265f7c300 +61472) that only store mirrors were checked against, and
// lookups (xsh_find) return the first match: the stale one.
static void xsh_retire_overlaps(uint64_t a, uint64_t sz) {
    for (int k = 0; k < nxsh;) {
        XfbShadow *o = &xsh[k];
        if (o->base >= a + sz || a >= o->base + o->size) { k++; continue; }
        static int nlog;
        if (nlog++ < 40) LOG("[vk] mirror %llx +%llu retired (overlapped by %llx +%llu)\n", (unsigned long long)o->base,
                             (unsigned long long)o->size, (unsigned long long)a, (unsigned long long)sz);
        xsh_drop(k);
        xsh_count(&xsh_n_retired, "retired (overlapped)");
    }
}

static void xsh_stored(int stage, Range writes, bool slot_zero_only, bool defer) {
    if (!xsh_store_on()) return;
    static int dedup = -1;
    if (dedup < 0) {
        const char *e = getenv("XCDE_MIRROR_DEDUP");
        dedup = !e || atoi(e) != 0;
    }
    // The verified point writers address only storage slot 0. Other slots can retain
    // bindings from previous draws, including a mirror for a separate output buffer.
    const int slots = slot_zero_only || writes.size ? 1 : 16;
    for (int i = 0; i < slots; i++) {
        uint64_t a = st.sbuf[stage][i].addr, sz = st.sbuf[stage][i].size;
        if (a < HEAP_BASE || !sz) continue;
        // Multiple NVN storage slots can bind the same heap interval. The draw has
        // already finished recording its stores, so refreshing an identical range twice adds no visibility.
        if (dedup) {
            bool seen = false;
            for (int prev = i - 1; prev >= 0; prev--) {
                Range earlier = st.sbuf[stage][prev];
                if (!earlier.size || earlier.addr < HEAP_BASE || earlier.addr >= a + sz || a >= earlier.addr + earlier.size)
                    continue;
                // An intervening overlapping binding may have retired or replaced this mirror.
                seen = earlier.addr == a && earlier.size == sz;
                break;
            }
            if (seen) continue;
        }
        if (sz > (1ull << 20)) { xsh_retire_overlaps(a, sz); continue; }
        XfbShadow *s = NULL;
        for (int k = 0; k < nxsh; k++) if (xsh[k].base == a && xsh[k].size == sz) s = &xsh[k];
        if (!s) {
            // [XCDE] T205 (third look, the user's shot: Shulk's face as strips after dying in a battle, log without any
            // overlapping new mirror): a store into a range that only overlaps a mirror (another base / size than the
            // one it was made for) refreshed nothing - and since draws read the mirror, no in-place read was ever
            // noted for the new range either, so the stale copy stayed. The overlapping part is copied now.
            // XCDE_MIRROR_OVERLAP=0: as before.
            static int ov = -1;
            if (ov < 0) ov = !(getenv("XCDE_MIRROR_OVERLAP") && atoi(getenv("XCDE_MIRROR_OVERLAP")) == 0);
            // The user's log after a defeat: mirror 7265eeda00 +72160, stores 7265ef5900 +72160 every frame - the same
            // buffer moved up 32 KB. Draws reading the new range found the old mirror and ran off its end (the strips).
            // A store reaching past an overlapping mirror retires it: reads go to the heap, and the next store makes
            // a mirror of the new range. A store inside a mirror refreshes that part.
            bool outside = false;
            for (int k = 0; ov && k < nxsh; k++) {
                XfbShadow *o = &xsh[k];
                if (o->base < a + sz && a < o->base + o->size && (a < o->base || a + sz > o->base + o->size)) outside = true;
            }
            if (outside) xsh_retire_overlaps(a, sz);
            bool covered = false;
            for (int k = 0; ov && k < nxsh; k++) {
                XfbShadow *o = &xsh[k];
                uint64_t lo = a > o->base ? a : o->base, hi = a + sz < o->base + o->size ? a + sz : o->base + o->size;
                if (lo >= hi) continue;
                if (defer) {
                    if (!o->dirty) { o->dirty_lo = lo; o->dirty_hi = hi; }
                    else {
                        if (lo < o->dirty_lo) o->dirty_lo = lo;
                        if (hi > o->dirty_hi) o->dirty_hi = hi;
                    }
                    o->dirty = true;
                    xsh_dirty_any = true;
                } else {
                    static int nlog;
                    if (nlog++ < 20) LOG("[vk] mirror %llx +%llu refreshed by an overlapping store %llx +%llu\n", (unsigned long long)o->base,
                                         (unsigned long long)o->size, (unsigned long long)a, (unsigned long long)sz);
                    xsh_copy(o, vk_cmd(), lo, hi - lo);
                }
                if (a >= o->base && a + sz <= o->base + o->size) covered = true;
            }
            if (covered) continue;
            bool want = false;
            for (int k = 0; k < nwant; k++) want |= xsh_want[k] >= a && xsh_want[k] < a + sz;
            if (!want) continue;
            xsh_retire_overlaps(a, sz);
            XfbShadow *made = xsh_written(a, sz, a, sz);  // (issue #25: the one it made - not "the slot after n0", which a retire can move)
            if (made) made->sb = true;
            continue;
        }
        if (defer) {  // [XCDE] Phase 2B: the pass stays open; xsh_flush_dirty copies this once when it ends
            uint64_t lo = writes.size && !s->sb ? writes.addr : a;
            uint64_t hi = lo + (writes.size && !s->sb ? writes.size : sz);
            if (!s->dirty) { s->dirty_lo = lo; s->dirty_hi = hi; }
            else {
                if (lo < s->dirty_lo) s->dirty_lo = lo;
                if (hi > s->dirty_hi) s->dirty_hi = hi;
            }
            s->dirty = true;
            xsh_dirty_any = true;
            continue;
        }
        if (writes.size && !s->sb)
            xsh_copy(s, vk_cmd(), writes.addr, writes.size);
        else
            xsh_copy(s, vk_cmd(), a, sz);
    }
}

// [XCDE] Phase 2B: XCDE_XSH_LAZY=1 defers the store-mirror refresh of a writer that stays in the open writer pass and
// copies it once when that pass ends, instead of ending the pass and copying the whole mirror on every writer draw.
// Off by default: it changes when the mirror contents become visible, so it is A/B tested against T205 (characters).
static bool xsh_lazy_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("XCDE_XSH_LAZY");
        on = e && atoi(e) != 0;
        if (on) LOG("[vk] store mirrors: deferred until the writer pass ends\n");
    }
    return on != 0;
}

// [XCDE] Phase 2B: called when a render pass ends (no pass is open), so the copies can order against the stores the
// writer draws of that pass made. Each dirty mirror is copied once, however many writers refreshed it.
static void xsh_flush_dirty(VkCommandBuffer cb) {
    xsh_dirty_any = false;
    for (int i = 0; i < nxsh; i++) {
        XfbShadow *s = &xsh[i];
        if (!s->dirty) continue;
        uint64_t lo = s->dirty_lo, hi = s->dirty_hi;
        s->dirty = false;
        if (lo < s->base) lo = s->base;
        if (hi > s->base + s->size) hi = s->base + s->size;
        if (lo < hi) xsh_copy(s, cb, lo, hi - lo);
    }
}

// [XCDE] Phase 2B: may this writer stay in the open writer pass with its mirror refresh deferred? Only the sparse
// skinning writer, only when its slot 0 exactly matches an existing mirror (so the range to copy is known), no other
// bound slot is covered by a mirror (nothing would refresh it), and none of the draw's vertex streams reads a mirror
// whose contents are still deferred.
static bool xsh_defer_ok(const Prog *pr, int stage) {
    if (!xsh_lazy_on() || !xsh_store_on() || !pr || pr->point_writer != WRITER_SPARSE) return false;
    Range target = st.sbuf[stage][0];
    if (target.addr < HEAP_BASE || !target.size || target.size > (1ull << 20)) return false;
    bool exact = false;
    for (int k = 0; k < nxsh; k++)
        if (xsh[k].base == target.addr && xsh[k].size == target.size) { exact = true; break; }
    if (!exact) return false;
    for (int i = 1; i < 16; i++) {
        uint64_t a = st.sbuf[stage][i].addr, sz = st.sbuf[stage][i].size;
        if (a < HEAP_BASE || !sz) continue;
        for (int k = 0; k < nxsh; k++)
            if (xsh[k].base < a + sz && a < xsh[k].base + xsh[k].size) return false;
    }
    for (int v = 0; v < 16; v++) {
        uint64_t a = st.vbuf[v].addr, sz = st.vbuf[v].size;
        if (a < HEAP_BASE || !sz) continue;
        for (int k = 0; k < nxsh; k++)
            if (xsh[k].dirty && xsh[k].base < a + sz && a < xsh[k].base + xsh[k].size) return false;
    }
    return true;
}

static Range linear_point_write_range(const Prog *pr, bool indexed, uint32_t mode,
                                      uint32_t first, uint32_t count, uint32_t instances) {
    if (pr->point_writer != WRITER_LINEAR || indexed || mode != 0 || instances != 1) return (Range){0};
    Range buffer = st.sbuf[0][0];
    uint64_t offset = (uint64_t)first * 48;
    uint64_t size = (uint64_t)count * 48;
    if (buffer.addr < HEAP_BASE || (buffer.addr & 3) || offset + size > buffer.size || offset + size > UINT32_MAX ||
        buffer.addr - HEAP_BASE > gmem_size || buffer.size > gmem_size - (buffer.addr - HEAP_BASE))
        return (Range){0};
    return (Range){buffer.addr + offset, size};
}

static Range grass_writer_range(const Prog *pr, bool indexed, uint32_t mode,
                                uint32_t first, uint32_t count, uint32_t instances) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("XCDE_GRASS_MIRROR_RANGE");
        on = !e || atoi(e) != 0;
    }
    return on ? linear_point_write_range(pr, indexed, mode, first, count, instances) : (Range){0};
}

// [XCDE] Phase 0 diagnostics (XCDE_STG_TRACE=1, or any LARECOMP_GPUPROF_AT / F12 frame): why a vertex-store "writer"
// draw does or does not share the open writer pass, and which storage-buffer binding made a mirror relevant. This only
// observes: no recorded command changes. Rate-limited per presented frame so a steady-state log stays readable.
static bool stg_trace_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("XCDE_STG_TRACE");
        on = e && atoi(e) != 0;
    }
    return on != 0 || g_gpuprof_frame;
}
static bool stg_trace_room(void) {
    static uint64_t frame = ~0ull;
    static unsigned n;
    uint64_t f = renderer_present_count();
    if (f != frame) { frame = f; n = 0; }
    return ++n <= 400;
}

// [XCDE] T-STG-WRITERS: would xsh_stored(stage) act for the current storage-buffer bindings? Only when one of them
// overlaps a mirror or holds an address noted as an in-place read of GPU-written data (otherwise it skips them all).
static bool xsh_stage_relevant(int stage) {
    if (!xsh_store_on() || (!nwant && !nxsh)) return false;
    for (int i = 0; i < 16; i++) {
        uint64_t a = st.sbuf[stage][i].addr, sz = st.sbuf[stage][i].size;
        if (a < HEAP_BASE || !sz) continue;
        for (int k = 0; k < nxsh; k++)
            if (xsh[k].base < a + sz && a < xsh[k].base + xsh[k].size) {
                if (stg_trace_on() && stg_trace_room())
                    LOG("[stg] f%llu xsh: stage %d slot %d %llx+%llu overlaps mirror %d %llx+%llu\n",
                        (unsigned long long)renderer_present_count(), stage, i, (unsigned long long)a,
                        (unsigned long long)sz, k, (unsigned long long)xsh[k].base, (unsigned long long)xsh[k].size);
                return true;
            }
        if (sz <= (1ull << 20))
            for (int k = 0; k < nwant; k++)
                if (xsh_want[k] >= a && xsh_want[k] < a + sz) {
                    if (stg_trace_on() && stg_trace_room())
                        LOG("[stg] f%llu xsh: stage %d slot %d %llx+%llu holds noted in-place read %d at %llx\n",
                            (unsigned long long)renderer_present_count(), stage, i, (unsigned long long)a,
                            (unsigned long long)sz, k, (unsigned long long)xsh_want[k]);
                    return true;
                }
    }
    return false;
}

static uint64_t g_direct_limit;  // (declared again below with its note)
// [XCDE] T-CPU-WRITERS (cpu_writers.h): the fingerprinted character point writers run on the CPU at translation time;
// their draws never reach the GPU. Their stores go to the guest heap (the next writer of a morph chain reads them back)
// and each written window is published as a snapshot that the vertex fetches of later draws read instead of the heap
// (cw_lookup in guest_direct): the two skinning arenas are reused by every character of a frame, so a draw recorded
// for character A must keep reading A's matrices although the CPU has written B's over them by the time the GPU runs it.
// A window is published lazily, at the first fetch from it (a later writer of the same window before any fetch replaced
// it on the GPU too). Snapshots live for the presented frame: the next frame's fetches before its own writers read the
// heap, which holds what the last writer stored - as on the GPU. Mirrors (T197) of a written range are retired.
// Off by default (XCDE_CPU_WRITERS=1 turns it on; =2 verifies against the GPU). Banquet Hall, 4K, RX 6900 XT +
// Ryzen 7 5700X3D: the LBS writers match the GPU word for word (=2), the morph-delta writer in all but one packed word
// a draw (off by one unit), and the characters render right; GPU busy drops ~0.27 ms a
// frame - but running ~23k points (0.35-0.7 ms with 3 helper threads, FMA bodies) and publishing (~0.1 ms) sit on the
// render worker early in the frame, where the GPU already waits for it: 178 -> 172 fps. It pays off only once the
// points run off the worker's path (asynchronously, before the submission that reads them).
typedef struct { uint64_t base, size, slot; bool gw; uint64_t frame; } CwOverride;  // guest range [base, base + size) is read at slot
// (gw: written by a hoisted GPU writer, T-SKIN-HOIST - the slot is the only copy; the heap never received those bytes.
// frame: the frame whose CW_SLACK third holds the slot - a gw window outlives one frame boundary, cw_new_frame)
#define CW_NOVR 128
#define CW_NPEND 64
static CwOverride cw_ovr[CW_NOVR];
static int cw_novr;
static struct { uint64_t lo, hi; } cw_pend[CW_NPEND];
static int cw_npend;
static uint64_t cw_frame = ~0ull, cw_next, cw_end;
static uint64_t cw_third_seq[3];  // [XCDE] last submission seq that wrote/read each CW_SLACK third (prevents 3-frame wrap overwrite)
static bool cw_sub_used;          // [XCDE] current submission touched CW_SLACK (even if overrides are later dropped before submit)
static bool cw_slack_ok;
static uint64_t cw_stat_draws, cw_stat_points, cw_stat_published, cw_stat_bytes, cw_stat_fallback, cw_ns_run, cw_ns_pub, cw_ns_total;
// XCDE_CPU_WRITERS=2 (diagnostics): the CPU result goes to a side copy, the GPU still runs the draw, and the draw is
// flushed and compared word by word (cw_verify_check, after the draw is recorded)
static bool cw_verify_mode;
static struct { uint32_t *heap_copy; uint64_t lo, hi; uint64_t vs; bool armed; } cw_ver;
// [XCDE] T-SKIN-ONCE: the game skins every character mesh again before its shadow draws - the same linear writer with
// the same bones, model matrix and vertex streams, into the same arena (Banquet Hall: ~1/3 of the writer points). Within
// a frame those inputs cannot change (the CPU wrote them before the command list ran; an inline uniform update clears
// the table), so a repeat is served from the snapshot of the first run instead of running again: its bytes are copied
// back into the arena and the write continues as if computed (same pending / publish path, same heap contents).
// XCDE_CW_DEDUPE=0 turns it off.
#define CW_KEY_STREAMS 4
typedef struct {
    uint64_t fp;                 // program fingerprint
    uint32_t first, count;
    uint32_t attr_mask, used_streams;
    uint64_t s0, s0n;            // output binding (storage slot 0)
    uint64_t ub[15][2];          // the vertex stage's uniform bindings
    const uint8_t *src[CW_KEY_STREAMS];
    uint64_t src_sz[CW_KEY_STREAMS];  // byte size of each bound input stream (for input-overlap invalidation)
    uint32_t stride[CW_KEY_STREAMS], fmt[CW_KEY_STREAMS];
} CwKey;
typedef struct { CwKey k; uint64_t lo, hi; const uint8_t *snap; bool dead; } CwDone;
#define CW_NDONE 192
static CwDone cw_done[CW_NDONE];
static int cw_ndone;
static uint64_t cw_stat_dedup, cw_stat_dedup_pts;
static bool cw_since_barrier;  // (a CPU-run writer since the game's last barrier: T-SKIN-BARRIER)
static bool cw_dedupe_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("XCDE_CW_DEDUPE"); on = !e || atoi(e) != 0; }
    return on;
}
static void cw_done_published(uint64_t lo, uint64_t hi, uint64_t slot) {  // (a window [lo, hi) now sits at slot)
    for (int i = 0; i < cw_ndone; i++) {
        CwDone *d = &cw_done[i];
        if (!d->dead && !d->snap && lo <= d->lo && d->hi <= hi) d->snap = (const uint8_t *)(uintptr_t)(slot + (d->lo - lo));
    }
}
static void cw_done_overwritten(uint64_t lo, uint64_t hi) {  // (heap bytes [lo, hi) rewritten: unpublished results & cached inputs invalidated)
    for (int i = 0; i < cw_ndone; i++) {
        CwDone *d = &cw_done[i];
        if (d->dead) continue;
        if (!d->snap && d->lo < hi && lo < d->hi) { d->dead = true; continue; }
        bool hit = false;
        for (int q = 0; q < 15 && !hit; q++) {
            uint64_t ua = d->k.ub[q][0];
            if (!ua) continue;
            uint64_t un = d->k.ub[q][1] ? d->k.ub[q][1] : 256;
            if (ua < hi && lo < ua + un) hit = true;
        }
        for (int s = 0; s < CW_KEY_STREAMS && !hit; s++) {
            uint64_t sa = (uint64_t)(uintptr_t)d->k.src[s];
            if (!sa) continue;
            uint64_t sn = d->k.src_sz[s] ? d->k.src_sz[s] : 1;
            if (sa < hi && lo < sa + sn) hit = true;
        }
        if (hit) d->dead = true;
    }
}

static const void *cw_program(uint64_t fingerprint, uint64_t code) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("XCDE_CPU_WRITERS"); on = e ? atoi(e) : 0; cw_verify_mode = on == 2; }
    const CwProgram *p = cw_find(fingerprint);
    static uint64_t logged[16];
    bool seen = false;
    for (int i = 0; i < 16; i++) if (logged[i] == code) seen = true;
    if (!seen) {
        for (int i = 0; i < 16; i++) if (!logged[i]) { logged[i] = code; break; }
        LOG("[cw] point writer vs %llx fingerprint %016llx: %s\n", (unsigned long long)code, (unsigned long long)fingerprint,
            !p ? "GPU (no CPU body)" : on ? "CPU" : "GPU (XCDE_CPU_WRITERS=0)");
    }
    return on ? p : NULL;
}

// the snapshot area: the top CW_SLACK bytes of the imported heap, beyond the heap the game set (SetHeapSize) - mapped,
// GPU-visible through the same buffer as the heap, and never touched by the game. Frame f writes third f % 3 (the
// game waits for each frame's GPU work before the next, so a third is free again two frames later).
static void cw_bindings_changed(void);
static void cw_new_frame(void) {
    uint64_t f = renderer_present_count();
    if (f == cw_frame) return;
    bool had = cw_novr != 0 || cw_npend != 0;
    // [XCDE] Issue #337: the first draws of a frame read what the previous frame's skinning writers left in the arena
    // (the morph chain's previous pose, the swimming wake's vertex fetch). On Maxwell those bytes stay in memory; a
    // hoisted run only ever wrote its slot, so wiping its window here sent those readers to stale heap bytes (the
    // slab across the water, faces and boots missing). Keep the previous frame's hoisted windows for one more frame:
    // their third is not reused before frame + 3, and cw_note_submit keeps it busy while they are bound.
    int keep = 0;
    for (int i = 0; i < cw_novr; i++)
        if (cw_ovr[i].gw && cw_ovr[i].frame + 1 == f && cw_frame + 1 == f) cw_ovr[keep++] = cw_ovr[i];
    cw_frame = f;
    cw_novr = keep;
    cw_npend = 0;
    cw_ndone = 0;
    if (had) cw_bindings_changed();
    xsh_retire_cpu_written();
    if (keep) cw_sub_used = true;
    uint64_t top = gmem_size < HEAP_MAX ? gmem_size : HEAP_MAX;
    if (g_vk.props.limits.maxStorageBufferRange && top > g_vk.props.limits.maxStorageBufferRange)
        top = g_vk.props.limits.maxStorageBufferRange;
    top &= ~0xFFFFull;
    cw_slack_ok = gmem_buf && top >= CW_SLACK && kernel_heap_size() <= top - CW_SLACK;
    uint64_t third = CW_SLACK / 3 & ~0xFFFFull;
    uint64_t slot_idx = f % 3;
    if (cw_slack_ok && cw_third_seq[slot_idx] > vk_completed_seq())
        vk_wait_seq(cw_third_seq[slot_idx]);
    cw_next = HEAP_BASE + top - CW_SLACK + third * slot_idx;
    cw_end = cw_next + third;
}

static void cw_on_gmem_grow(void) {
    if (cw_slack_ok && cw_next < HEAP_BASE + kernel_heap_size()) cw_slack_ok = false;
}

static void cw_reset(void) {
    cw_frame = ~0ull;
    cw_next = cw_end = 0;
    cw_novr = cw_npend = cw_ndone = 0;
    cw_slack_ok = false;
    cw_since_barrier = false;
    cw_sub_used = false;
    memset(cw_third_seq, 0, sizeof cw_third_seq);
}

// [XCDE] Issue #337: any mid-frame submission (e.g. split_submit) while CW_SLACK overrides are live or were read
// in this submission may access the current frame's CW_SLACK third on the GPU, so keep cw_third_seq[cw_frame % 3]
// at the latest submission even if all overrides were later invalidated before submit.
static void cw_note_submit(uint64_t seq) {
    if ((cw_novr != 0 || cw_sub_used) && cw_frame != ~0ull && seq > cw_third_seq[cw_frame % 3])
        cw_third_seq[cw_frame % 3] = seq;
    for (int i = 0; i < cw_novr; i++)  // (#337: windows carried over from the previous frame read its third)
        if (cw_ovr[i].frame != cw_frame && seq > cw_third_seq[cw_ovr[i].frame % 3]) cw_third_seq[cw_ovr[i].frame % 3] = seq;
    cw_sub_used = false;
}

static void cw_bindings_changed(void) {  // (fetches and storage tables resolved before now may name another snapshot)
    ss.vb_known = 0;
    ss.known &= ~SS_IB;
    g_fast_gen++;
    g_stage_desc_gen[0]++;
    g_stage_desc_gen[1]++;
    g_stage_sbuf_gen[0]++;
    g_stage_sbuf_gen[1]++;
}

static void cw_publish(uint64_t lo, uint64_t hi) {
    // the union with the snapshots it overlaps (the heap holds the newest bytes of all of them); those are dropped
    for (int i = 0; i < cw_novr;) {
        CwOverride *o = &cw_ovr[i];
        if (o->base < hi && lo < o->base + o->size) {
            if (o->base < lo) lo = o->base;
            if (o->base + o->size > hi) hi = o->base + o->size;
            *o = cw_ovr[--cw_novr];
            i = 0;
            continue;
        }
        i++;
    }
    uint64_t n = hi - lo, at = (cw_next + 255) & ~255ull;
    cw_bindings_changed();
    if (!cw_slack_ok || cw_novr == CW_NOVR || at + n > cw_end) {  // (no room: the heap is read in place)
        static int nlog;
        if (nlog++ < 8) LOG("[cw] no room to publish %llx +%llu (%d snapshots, %llu bytes left)\n", (unsigned long long)lo,
                            (unsigned long long)n, cw_novr, (unsigned long long)(cw_end > at ? cw_end - at : 0));
        cw_stat_fallback++;
        return;
    }
    uint64_t t0 = plat_now_ns();
    memcpy((void *)(uintptr_t)at, (const void *)(uintptr_t)lo, n);
    cw_ns_pub += plat_now_ns() - t0;
    cw_next = at + n;
    cw_third_seq[cw_frame % 3] = vk_pending_seq();
    cw_sub_used = true;
    cw_ovr[cw_novr++] = (CwOverride){lo, n, at, false, cw_frame};
    cw_done_published(lo, lo + n, at);
    cw_stat_published++;
    cw_stat_bytes += n;
}

static void cw_publish_overlapping(uint64_t addr, uint64_t end) {
    for (int i = 0; i < cw_npend;) {
        if (cw_pend[i].lo < end && addr < cw_pend[i].hi) {
            uint64_t lo = cw_pend[i].lo, hi = cw_pend[i].hi;
            cw_pend[i] = cw_pend[--cw_npend];
            cw_publish(lo, hi);
            i = 0;
            continue;
        }
        i++;
    }
}

// guest_direct: a vertex / index fetch at [addr, addr + size) of a range the CPU writers stored - publish what is
// pending there, then read the snapshot
static bool cw_lookup(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    cw_new_frame();
    uint64_t end = size == ~0ull || addr + size < addr ? addr + 1 : addr + size;
    cw_publish_overlapping(addr, end);
    for (int i = 0; i < cw_novr; i++) {
        CwOverride *o = &cw_ovr[i];
        if (addr < o->base || addr >= o->base + o->size) continue;
        *buf = gmem_buf;
        *off = o->slot - HEAP_BASE + (addr - o->base);
        g_direct_limit = o->base + o->size - addr;
        cw_sub_used = true;
        return true;
    }
    return false;
}

// cbuf_info: a storage buffer binding whose start lies in a snapshot reads the snapshot (the character's vertex shaders
// load their skinning matrices with LDG through storage slot 0); clamp the bound size so reads never spill into the next slot.
static uint64_t cw_remap_storage(uint64_t addr, uint64_t *size) {
    for (int i = 0; i < cw_novr; i++) {
        const CwOverride *o = &cw_ovr[i];
        if (addr >= o->base && addr < o->base + o->size) {
            uint64_t avail = o->base + o->size - addr;
            if (size && (*size == 0 || *size > avail)) *size = avail;
            cw_sub_used = true;
            return o->slot + (addr - o->base);
        }
    }
    return addr;
}

// [XCDE] diagnostics: XCDE_NO_CHARS=1 drops the skinned characters - the point writers (the morph / bone-matrix
// writers, point_writer_program) and every draw whose vertex shader then reads what they wrote, through a vertex stream
// or storage slot 0 - so an A/B run measures what the characters cost in all (G-buffer, shadows, feedback copies,
// pass breaks). =2 keeps them and only counts them ([nochars] in the log every 1000 frames).
static int nochars_mode = -1;
static bool nochars_on(void) {
    if (nochars_mode < 0) { const char *e = getenv("XCDE_NO_CHARS"); nochars_mode = e ? atoi(e) : 0; }
    return nochars_mode != 0;
}
static bool nochars_skip(const Prog *pr, const CmdRec *r) {
    static struct { uint64_t lo, hi; } wr[256];
    static int nwr;
    static uint64_t n_writer, n_reader, n_other, frame0 = ~0ull;
    uint64_t f = renderer_present_count();
    if (frame0 == ~0ull) frame0 = f;
    if (f - frame0 >= 1000) {
        LOG("[nochars] %s: %.1f writer + %.1f reader draws a frame (%d written ranges, %.1f other draws a frame)\n",
            nochars_mode == 2 ? "counted" : "dropped", n_writer / 1000.0, n_reader / 1000.0, nwr, n_other / 1000.0);
        n_writer = n_reader = n_other = 0;
        frame0 = f;
    }
    if (pr->point_writer != WRITER_UNKNOWN) {
        Range s = st.sbuf[0][0];
        if (nochars_mode == 3 && f == 9500) {  // (trace: are later writers recomputing what an earlier one wrote?)
            uint64_t h = 1469598103934665603ull;
            for (int k = 3; k < 18; k++) {
                if (!(pr->vi->cbuf_mask & (1u << k))) continue;
                Range u = st.ubuf[0][k - 3];
                uint64_t n = pr->vi->cbuf_size[k] ? pr->vi->cbuf_size[k] : 256;
                if ((pr->vi->cbuf_dynamic & (1u << k)) && u.size) n = u.size > 0x10000 ? 0x10000 : u.size;
                if (u.size && u.size < n) n = u.size;
                const uint8_t *q = (const uint8_t *)(uintptr_t)u.addr;
                for (uint64_t b = 0; q && b < n; b++) h = (h ^ q[b]) * 1099511628211ull;
                h = (h ^ (uint64_t)k) * 1099511628211ull;
            }
            uint64_t va[2] = {0, 0};
            for (int a = 0; a < 2 && a < st.nattrib; a++) { uint32_t sidx = (st.attrib[a] >> 8) & 0x1F; if (sidx < 16) va[a] = st.vbuf[sidx].addr + (st.attrib[a] >> 13); }
            LOG("[nochars] w vs %llx n %u s0 %llx+%llu in %016llx cb3 %llx cb4 %llx va %llx %llx rt %d depth %d\n",
                (unsigned long long)pr->code[0], (unsigned)r->x[2], (unsigned long long)s.addr, (unsigned long long)s.size,
                (unsigned long long)h, (unsigned long long)st.ubuf[0][0].addr, (unsigned long long)st.ubuf[0][1].addr,
                (unsigned long long)va[0], (unsigned long long)va[1], st.rt.ncolor, st.rt.depth != NULL);
        }
        if (s.addr && s.size) {
            bool known = false;
            for (int i = 0; i < nwr; i++) if (wr[i].lo == s.addr && wr[i].hi == s.addr + s.size) known = true;
            if (!known && nwr < 256) { wr[nwr].lo = s.addr; wr[nwr].hi = s.addr + s.size; nwr++; }
        }
        n_writer++;
        return nochars_mode == 1;
    }
    bool reads = false;
    for (int i = 0; i < nwr && !reads; i++) {
        if (pr->vi->uses_gmem) {  // (the character vertex shaders load their matrices with LDG through storage slot 0)
            Range s = st.sbuf[0][0];
            reads = s.addr && s.addr < wr[i].hi && wr[i].lo < s.addr + (s.size ? s.size : 1);
        }
        for (int a = 0; a < st.nattrib && a < 32 && !reads; a++) {  // (the morphed vertices: attributes it fetches)
            if (!(pr->vi->attr_mask & (1u << a)) || !(st.attrib[a] & 0xFF)) continue;
            uint32_t s = (st.attrib[a] >> 8) & 0x1F;
            if (s >= 16) continue;
            Range v = st.vbuf[s];
            reads = v.addr && v.addr < wr[i].hi && wr[i].lo < v.addr + (v.size ? v.size : 1);
        }
    }
    if (!reads) { n_other++; return false; }
    n_reader++;
    if (nochars_mode == 3 && f == 9500)
        LOG("[nochars] r vs %llx s0 %llx rt %d depth %d\n", (unsigned long long)pr->code[0],
            (unsigned long long)(pr->vi->uses_gmem ? st.sbuf[0][0].addr : 0), st.rt.ncolor, st.rt.depth != NULL);
    return nochars_mode == 1;
}

// a draw of a CPU-run writer program: run it here and drop it. false: not possible for this draw - the GPU runs it.
static bool cw_draw(const Prog *pr, const CmdRec *r, bool indexed, uint32_t mode) {
    const CwProgram *cp = pr->cpu_writer;
    if (indexed || mode != 0 || st.xfb_on || !gmem_size) return false;
    uint32_t first = (uint32_t)r->x[1], count = (uint32_t)r->x[2], inst = r->x[4] ? (uint32_t)r->x[4] : 1;
    if (inst != 1 || !count) return false;
    static CwCtx c;  // (the worker thread only)
    memset(&c, 0, sizeof c);
    for (int i = 0; i < 16; i++) {
        uint32_t *e = &c.drv[(0x110 + 16 * i) / 4];
        e[0] = (uint32_t)st.sbuf[0][i].addr;
        e[1] = (uint32_t)(st.sbuf[0][i].addr >> 32);
        e[2] = (uint32_t)st.sbuf[0][i].size;
    }
    // (as cbuf_info: c1 = the compiler constants after the shader code, c3 + i = the game's buffer i, read up to the size
    // the shader declares - or the whole bound range when indexed by a register - with zeros past a shorter binding)
    const NvnShaderStage *vss = &st.program->stages[0];
    if (vss->code_addr) {
        c.cb[1] = (const uint32_t *)(uintptr_t)(vss->code_addr + vss->const_offset);
        c.cb_words[1] = pr->vi->cbuf_size[1] / 4;
    }
    for (int k = 3; k < 18; k++) {
        Range u = st.ubuf[0][k - 3];
        if (!u.addr) continue;
        uint64_t size = pr->vi->cbuf_size[k] ? pr->vi->cbuf_size[k] : 256;
        if ((pr->vi->cbuf_dynamic & (1u << k)) && u.size) size = u.size > 0x10000 ? 0x10000 : u.size;
        c.cb[k] = (const uint32_t *)(uintptr_t)u.addr;
        c.cb_words[k] = (u.size && u.size < size ? u.size : size) / 4;
    }
    const uint8_t *src[2] = {NULL, NULL};
    uint32_t stride[2] = {0, 0};
    VkFormat fmt[2] = {VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED};
    for (int i = 0; i < 2; i++) {
        if (!(cp->attr_mask & (1u << i))) continue;
        uint32_t a = i < st.nattrib ? st.attrib[i] : 0;
        uint32_t f = a & 0xFF, s = (a >> 8) & 0x1F, o = a >> 13;
        if (!f || s >= 16) continue;  // unbound: (0, 0, 0, 1)
        fmt[i] = vertex_format(f);
        uint32_t bytes = cw_format_bytes(fmt[i]);
        uint32_t sd = s < (uint32_t)st.nstream ? st.stream[s][0] : 0;
        uint32_t div = s < (uint32_t)st.nstream ? st.stream[s][1] : 0;
        Range vb = st.vbuf[s];
        if (!bytes || div || !vb.addr || vb.addr < HEAP_BASE || vb.addr + vb.size > HEAP_BASE + gmem_size ||
            (uint64_t)(first + count - 1) * sd + o + bytes > vb.size) {
            static int nlog;
            if (nlog++ < 8) LOG("[cw] vs %llx: attribute %d (format %u, stride %u, divisor %u, %llu bytes bound) left to the GPU\n",
                                (unsigned long long)pr->code[0], i, (unsigned)fmt[i], sd, div, (unsigned long long)vb.size);
            cw_stat_fallback++;
            return false;
        }
        // GPU-written inputs (a mirrored range) are not final at translation time
        for (int k = 0; k < nxsh; k++)
            if (xsh[k].base < vb.addr + vb.size && vb.addr < xsh[k].base + xsh[k].size) { cw_stat_fallback++; return false; }
        src[i] = (const uint8_t *)(uintptr_t)vb.addr + o;
        stride[i] = sd;
        float tf[4];
        uint32_t tu[4];
        if (!cw_fetch(fmt[i], src[i], (cp->uint_attr_mask >> i) & 1, tf, tu)) {
            static int nlog;
            if (nlog++ < 8) LOG("[cw] vs %llx: attribute %d format %u not handled: left to the GPU\n", (unsigned long long)pr->code[0], i, (unsigned)fmt[i]);
            cw_stat_fallback++;
            return false;
        }
    }
    cw_new_frame();
    // pending windows the writer may load (a chain reads back what the previous writer stored) are in the heap already
    c.heap = (uint32_t *)(uintptr_t)HEAP_BASE;
    c.heap_words = gmem_size / 4;
    Range s0v = st.sbuf[0][0];
    if (cw_verify_mode) {  // (a private copy of slot 0's range: the GPU's own run must see the heap untouched)
        if (s0v.addr < HEAP_BASE || !s0v.size || s0v.addr + s0v.size > HEAP_BASE + gmem_size) return false;
        static uint32_t *side;
        static uint64_t side_cap;
        uint64_t words = (s0v.size + 3) / 4 + 64;
        if (side_cap < words) { free(side); side = malloc(words * 4); side_cap = side ? words : 0; if (!side) return false; }
        memcpy(side, (const void *)(uintptr_t)s0v.addr, s0v.size);
        c.heap = side - (s0v.addr - HEAP_BASE) / 4;  // (only slot 0's words are ever touched through it)
    }
    c.lo = ~0ull;
    c.hi = 0;
    static int fma = -1;  // (cpu_writers.h: the bodies with the FMA instruction where the CPU has it)
    if (fma < 0) fma = SDL_HasAVX2();
    CwJob job = {fma ? cp->run_fma : cp->run, &c, {src[0], src[1]}, {fmt[0], fmt[1]}, {stride[0], stride[1]}, first, count};
    uint64_t t_run = plat_now_ns();
    CwKey key;
    CwDone *hit = NULL;
    bool dedupe = !cw_verify_mode && !cp->sparse && cw_dedupe_on();
    if (dedupe) {  // [XCDE] T-SKIN-ONCE
        memset(&key, 0, sizeof key);
        key.fp = pr->writer_hash;
        key.first = first;
        key.count = count;
        key.s0 = s0v.addr;
        key.s0n = s0v.size;
        for (int k = 0; k < 15; k++)  // (only the buffers the program reads: the others differ between the G-buffer and shadow views)
            if (pr->vi->cbuf_mask & (1u << (k + 3))) { key.ub[k][0] = st.ubuf[0][k].addr; key.ub[k][1] = st.ubuf[0][k].size; }
        for (int i = 0; i < 2; i++) {
            key.src[i] = src[i];
            key.src_sz[i] = src[i] ? (uint64_t)(first + count) * stride[i] + cw_format_bytes(fmt[i]) : 0;
            key.stride[i] = stride[i];
            key.fmt[i] = (uint32_t)fmt[i];
        }
        for (int i = 0; i < cw_ndone && !hit; i++)
            if (cw_done[i].snap && !cw_done[i].dead && !memcmp(&cw_done[i].k, &key, sizeof key)) hit = &cw_done[i];
    }
    if (hit) {
        memcpy((void *)(uintptr_t)hit->lo, hit->snap, hit->hi - hit->lo);
        c.lo = (hit->lo - HEAP_BASE) / 4;
        c.hi = (hit->hi - HEAP_BASE) / 4;
        c.bad = false;
        cw_stat_dedup++;
        cw_stat_dedup_pts += count;
    } else {
        cw_run_job(&job, !cp->sparse, &c.lo, &c.hi, &c.bad);  // (sparse: read-modify-write of shared records - in order)
    }
    if (!cw_verify_mode && c.hi > c.lo) {
        uint64_t wlo = HEAP_BASE + c.lo * 4, whi = HEAP_BASE + c.hi * 4;
        cw_done_overwritten(wlo, whi);
        if (dedupe && !hit && !c.bad) {
            if (cw_ndone == CW_NDONE) cw_ndone = 0;  // (full: start over - only the repeats are missed)
            cw_done[cw_ndone++] = (CwDone){key, wlo, whi, NULL, false};
        }
    }
    cw_since_barrier = true;
    if (cw_verify_mode) {
        cw_ver.heap_copy = c.heap + (s0v.addr - HEAP_BASE) / 4;
        cw_ver.lo = c.lo; cw_ver.hi = c.hi; cw_ver.vs = pr->code[0]; cw_ver.armed = c.hi > c.lo;
        return false;  // (the GPU runs it too; compared once it ran)
    }
    uint64_t dt_run = plat_now_ns() - t_run;
    cw_ns_run += dt_run;
    {   // (per program: ns per point)
        static uint64_t pns[8], ppts[8];
        int pi = (int)(cp - cw_programs);
        if (pi >= 0 && pi < 8) { pns[pi] += dt_run; ppts[pi] += count; }
        if (((cw_stat_draws + 1) & cw_stat_draws) == 0 && cw_stat_draws > 1000)
            for (int q = 0; q < (int)(sizeof cw_programs / sizeof cw_programs[0]); q++)
                if (ppts[q]) LOG("[cw]   %016llx: %llu points, %.1f ns each\n", (unsigned long long)cw_programs[q].fingerprint,
                                 (unsigned long long)ppts[q], (double)pns[q] / ppts[q]);
    }
    cw_stat_draws++;
    cw_stat_points += count;
    if ((cw_stat_draws & 4095) == 0) {
        static uint64_t f0, r0, p0, t0, d0, dp0;
        uint64_t f = renderer_present_count();
        if (f0 && f > f0)
            LOG("[cw] per frame: %.3f ms in writer draws (%.3f running, %.3f publishing); %.1f repeats served (%.0f points)\n",
                (cw_ns_total - t0) / 1e6 / (f - f0), (cw_ns_run - r0) / 1e6 / (f - f0), (cw_ns_pub - p0) / 1e6 / (f - f0),
                (double)(cw_stat_dedup - d0) / (f - f0), (double)(cw_stat_dedup_pts - dp0) / (f - f0));
        d0 = cw_stat_dedup; dp0 = cw_stat_dedup_pts;
        f0 = f; r0 = cw_ns_run; p0 = cw_ns_pub; t0 = cw_ns_total;
    }
    if ((cw_stat_draws & (cw_stat_draws - 1)) == 0)
        LOG("[cw] %llu writer draws on the CPU (%llu points, %.1f ms; %llu windows published, %.1f MB, %.1f ms; %llu left to the GPU)\n",
            (unsigned long long)cw_stat_draws, (unsigned long long)cw_stat_points, cw_ns_run / 1e6, (unsigned long long)cw_stat_published,
            cw_stat_bytes / 1048576.0, cw_ns_pub / 1e6, (unsigned long long)cw_stat_fallback);
    if (c.hi <= c.lo) return true;
    uint64_t lo = HEAP_BASE + c.lo * 4, hi = HEAP_BASE + c.hi * 4;
    Range s0 = st.sbuf[0][0];
    if (s0.addr <= lo && hi <= s0.addr + s0.size) lo = s0.addr;  // (the readers bind the buffer from its start)
    xsh_retire_overlaps(lo, hi - lo);
    for (int i = 0; i < cw_npend; i++)
        if (cw_pend[i].lo <= hi && lo <= cw_pend[i].hi) {
            if (cw_pend[i].lo < lo) lo = cw_pend[i].lo;
            if (cw_pend[i].hi > hi) hi = cw_pend[i].hi;
            cw_pend[i] = cw_pend[--cw_npend];
            i = -1;
        }
    if (cw_npend == CW_NPEND) { cw_publish(cw_pend[0].lo, cw_pend[0].hi); cw_pend[0] = cw_pend[--cw_npend]; }
    cw_pend[cw_npend].lo = lo;
    cw_pend[cw_npend].hi = hi;
    cw_npend++;
    return true;
}

// A GPU write to the real heap supersedes any private snapshot of that range.
static void cw_invalidate_gpu_write(uint64_t lo, uint64_t hi, uint64_t vs) {
    cw_done_overwritten(lo, hi);
    for (int i = 0; i < cw_npend; i++)
        if (cw_pend[i].lo < hi && lo < cw_pend[i].hi)
            cw_pend[i--] = cw_pend[--cw_npend];
    bool bindings_changed = false;
    for (int i = 0; i < cw_novr; i++) {
        CwOverride snapshot = cw_ovr[i];
        if (snapshot.base >= hi || lo >= snapshot.base + snapshot.size) continue;
        static int nlog;
        if (nlog++ < 8)
            LOG("[cw] GPU write overlapping snapshot %llx +%llu (vs %llx): snapshot dropped\n",
                (unsigned long long)snapshot.base, (unsigned long long)snapshot.size,
                (unsigned long long)vs);
        cw_ovr[i--] = cw_ovr[--cw_novr];
        bindings_changed = true;
    }
    if (bindings_changed) cw_bindings_changed();
}

// [XCDE] Issue #337: a hoisted writer (T-SKIN-HOIST) only ever writes its slot - the heap never receives those bytes.
// Before a hoisted window is dropped while any of it may still be read, write the slot back to its guest range, in
// order in the main command buffer, so the heap holds what Maxwell would have there:
//  - a GPU store or compute store into the arena (vs 72c291df00: a 60-byte record at the start of a bone block; a
//    writer that was not hoisted). Its binding is the whole arena, so what it really writes is unknown: spill every
//    hoisted window it overlaps, then it writes the heap and later readers read the heap. (Redirecting such stores
//    into the slot instead overran the slot into the next mesh's bones whenever the store was larger.)
//  - a transform feedback capture covering only part of a window (draw_, before the pass).
// (A later hoisted run over part of a window is merged instead: gw_merge.) The slot stays valid until this submission
// completes (cw_sub_used).
static void gw_spill(uint64_t base, uint64_t size, uint64_t slot) {
    if (!gmem_buf || !size || base < HEAP_BASE || slot < HEAP_BASE) return;
    vk_end_pass();
    st.rt_dirty = true;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkBufferCopy c = {slot - HEAP_BASE, base - HEAP_BASE, size};
    vkCmdCopyBuffer(cb, gmem_buf, gmem_buf, 1, &c);
    vk_full_barrier(cb);
    vc_mark_gpu(base - HEAP_BASE, base + size - HEAP_BASE);
    gw_note_gpu_store_range(base, base + size);
    atomic_store(&host_read_pending, true);
    cw_sub_used = true;
    gw_stat_spill++;
}
// Spill the hoisted windows overlapping [lo, hi) (exact: the write covers that range whole - skip windows inside it).
static void gw_spill_overlapping(uint64_t lo, uint64_t hi, bool exact) {
    for (int i = 0; i < cw_novr; i++) {
        const CwOverride *o = &cw_ovr[i];
        if (!o->gw || !(o->base < hi && lo < o->base + o->size)) continue;
        if (exact && lo <= o->base && o->base + o->size <= hi) continue;  // (overwritten whole: dropping is right)
        gw_spill(o->base, o->size, o->slot);
    }
}

// Publish snapshots for GPU storage reads and invalidate them for GPU stores.
// [XCDE] Issue #337: decide store vs read per stage (a fragment store or transform-feedback-only VS epilogue
// must not drop live VS storage snapshots through stale st.sbuf[0] bindings; XFB writes st.xfb_buf[0], which
// is invalidated separately at xfb_bytes). Verified point writers only address storage slot 0.
static void cw_gpu_access(const Prog *pr, bool xfb) {
    cw_new_frame();
    for (int stage = 0; stage < 3; stage++) {
        const ShaderInfo *si = stage == 0 ? pr->vi : stage == 1 ? pr->fi : pr->gi;
        if (!si || !si->uses_gmem) continue;
        bool stage_stores = si->uses_gmem_store && !(stage == 0 && xfb && si->xfb_only_store);
        int slots = (stage == 0 && pr->point_writer != WRITER_UNKNOWN) ? 1 : 16;
        for (int k = 0; k < slots; k++) {
            uint64_t a = st.sbuf[stage][k].addr, n = st.sbuf[stage][k].size;
            if (!a || !n) continue;
            if (stage_stores) {
                gw_spill_overlapping(a, a + n, false);  // (#337: what the store really writes is unknown)
                cw_invalidate_gpu_write(a, a + n, pr->code[0]);
            } else cw_publish_overlapping(a, a + n);
        }
    }
}

static void cw_verify_check(void) {
    cw_ver.armed = false;
    vk_end_pass();
    st.rt_dirty = true;
    renderer_flush();
    const uint32_t *gpu = (const uint32_t *)(uintptr_t)HEAP_BASE;
    uint64_t base = (st.sbuf[0][0].addr - HEAP_BASE) / 4;
    uint64_t n = 0, diff = 0, ulp = 0, first = ~0ull;
    for (uint64_t w = cw_ver.lo; w < cw_ver.hi; w++) {
        uint32_t a = gpu[w], b = cw_ver.heap_copy[w - base];
        n++;
        if (a == b) continue;
        int64_t d = (int64_t)a - (int64_t)b;
        if (d >= -64 && d <= 64) { ulp++; continue; }  // (rounding)
        diff++;
        if (first == ~0ull) first = w;
    }
    static uint64_t checks;
    checks++;
    if (diff || (checks & (checks - 1)) == 0) {
        LOG("[cw] verify vs %llx: %llu words, %llu equal, %llu within 64 ulp, %llu differ", (unsigned long long)cw_ver.vs,
            (unsigned long long)n, (unsigned long long)(n - diff - ulp), (unsigned long long)ulp, (unsigned long long)diff);
        if (diff) LOG(" (first at word %llu: gpu %08x cpu %08x)", (unsigned long long)(first - cw_ver.lo), gpu[first], cw_ver.heap_copy[first - base]);
        LOG("\n");
    }
}

static uint64_t g_direct_limit;  // (T175) bytes the buffer guest_direct returned holds from its offset (~0: the rest of it)
static inline bool guest_direct_with_cache(uint64_t addr, uint64_t size, VkBuffer *buf,
                                           VkDeviceSize *off, bool use_cache) {
    static int copy = -1;
    if (__builtin_expect(copy < 0, 0)) copy = getenv("LARECOMP_VK_COPY_VERTICES") != NULL;
    if (__builtin_expect(copy || addr < HEAP_BASE, 0)) return false;
    if (__builtin_expect(addr + size > HEAP_BASE + gmem_size, 0)) {
        if (kernel_heap_size() != gmem_tried) { gmem_tried = kernel_heap_size(); gmem_info(); }
        if (!gmem_buf || addr + size > HEAP_BASE + gmem_size) return false;
    }
    if (__builtin_expect(!gmem_buf, 0)) return false;
    g_direct_limit = ~0ull;
    if (__builtin_expect(cw_novr != 0 || cw_npend != 0, 0) && cw_lookup(addr, size, buf, off)) return true;  // (T-CPU-WRITERS)
    if (__builtin_expect(nxsh != 0, 0)) {  // (T175)
        XfbShadow *s = xsh_find(addr, size);
        static int short_on = -1;
        if (short_on < 0) short_on = !(getenv("XCDE_MIRROR_SHORT") && atoi(getenv("XCDE_MIRROR_SHORT")) == 0);
        if (s && s->sb && short_on && (size == ~0ull || addr + size > s->base + s->size)) {
            static uint64_t n_short;
            n_short++;
            if ((n_short & (n_short - 1)) == 0)
                LOG("[vk] mirror %llx +%llu shorter than a read %llx +%llu: read from the heap (%llu so far)\n",
                    (unsigned long long)s->base, (unsigned long long)s->size, (unsigned long long)addr,
                    (unsigned long long)size, (unsigned long long)n_short);
            s = NULL;
        }
        if (s) { *buf = s->buf; *off = addr - s->base; g_direct_limit = s->base + s->size - addr; return true; }
    }
    if (use_cache && __builtin_expect(vc_on != 0, 0) && vcache_lookup(addr, size, buf, off)) return true;
    if (__builtin_expect(pt_state == 1, 0) && vc_page_gpu[(addr - HEAP_BASE) / VC_PAGE] && xsh_store_on()) {  // (T197)
        bool k = false;
        for (int i = 0; i < nwant; i++) k |= xsh_want[i] == addr;
        if (!k) {
            if (nwant < 32) xsh_want[nwant++] = addr;
            else { xsh_want[xsh_want_next] = addr; xsh_want_next = (xsh_want_next + 1) & 31; }
        }
    }
    *buf = gmem_buf;
    *off = addr - HEAP_BASE;
    {   // (debugging) XCDE_TRACE_DIRECT=1: vertex / index ranges read in place from host memory, once per program and range
        static int tr = -1;
        if (__builtin_expect(tr < 0, 0)) tr = getenv("XCDE_TRACE_DIRECT") != NULL;
        if (__builtin_expect(tr != 0, 0)) audit("direct heap read: vs %llx fs %llx range %llx +%llu", (unsigned long long)audit_vs(), (unsigned long long)audit_fs(),
                      (unsigned long long)(addr & ~0xFFFull), (unsigned long long)size);
    }
    return true;
}

static inline bool guest_direct(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    return guest_direct_with_cache(addr, size, buf, off, true);
}

static int g_cs_n;  // (compute program table below)

// In-place reboot (device.c backend_reset; GPU idle): drop what is keyed by guest addresses - programs by code
// address (the old Prog / Pipe objects are leaked, so pipeline keys holding their pointers can't collide), compute
// programs, shared copies - and the heap import: its pages are replaced (re-imported on first use).
void vk_exec_reset(void) {
    vkq_drain();  // [XCDE] release nothing queued recording still references
    memset(desc_fast, 0, sizeof desc_fast);
    memset(desc_fast_rr, 0, sizeof desc_fast_rr);
    memset(gpu_frames,0,sizeof gpu_frames); gpu_last_tag=0; gpu_last_ms=-1;
    for (int i=0;i<SUBS;i++) {
        subs[i].ts=subs[i].upload_ts=false;
        subs[i].geometry_cached_count = 0;
    }
    if (gpu_draw_materials) {
        for (uint32_t i = 0; i < pipe_tab.cap; i++) {
            Pipe *pipe = pipe_tab.e[i].val;
            if (pipe && pipe->material_pipe) vkDestroyPipeline(g_vk.dev, pipe->material_pipe, NULL);
        }
        for (uint32_t i = 0; i < prog_tab.cap; i++) {
            Prog *program = prog_tab.e[i].val;
            if (!program || !program->material_layout) continue;
            vkDestroyPipelineLayout(g_vk.dev, program->material_layout, NULL);
            vkDestroyDescriptorSetLayout(g_vk.dev, program->material_set, NULL);
            vkDestroyShaderModule(g_vk.dev, program->material_vs, NULL);
            vkDestroyShaderModule(g_vk.dev, program->material_fs, NULL);
        }
    }
    if (prog_tab.cap) memset(prog_tab.e, 0, prog_tab.cap * sizeof *prog_tab.e);
    if (pipe_tab.cap) memset(pipe_tab.e, 0, pipe_tab.cap * sizeof *pipe_tab.e);
    prog_tab.n = pipe_tab.n = 0;
    prog_tab_gen++;
    pipe_tab_gen++;
    g_cs_n = 0;
    gcopy_gen++;
    nwant = 0;
    xsh_want_next = 0;
    xsh_cpu_check_frame = ~0ull;
    cw_reset();
    gw_reset();
    pthread_mutex_lock(&pw_lock); memset(pw_seen, 0, sizeof pw_seen); pthread_mutex_unlock(&pw_lock);  // [XCDE] issue #25: a new boot prewarms again
    for (int i = 0; i < nxsh; i++) vmaDestroyBuffer(g_vk.vma, xsh[i].buf, xsh[i].mem);  // (GPU idle; refilled on their next write)
    nxsh = 0;
    if (gmem_buf) {
        vkDestroyBuffer(g_vk.dev, gmem_buf, NULL);
        vkFreeMemory(g_vk.dev, gmem_mem, NULL);
        gmem_buf = VK_NULL_HANDLE;
        gmem_mem = VK_NULL_HANDLE;
    }
    if (gmem_stage.buf) vmaDestroyBuffer(g_vk.vma, gmem_stage.buf, gmem_stage.mem);
    memset(&gmem_stage, 0, sizeof gmem_stage);
    gmem_size = gmem_tried = 0;
    for (int i = 0; i < VC_TAB; i++)  // (the vertex cache: copies of the old pages)
        if (vc_tab[i].buf) vmaDestroyBuffer(g_vk.vma, vc_tab[i].buf, vc_tab[i].mem);
    memset(vc_tab, 0, sizeof vc_tab);
    vc_npend = 0;
    vc_free_dead(true);
    vc_bytes = 0;
    if (vc_page_gpu) memset(vc_page_gpu, 0, HEAP_MAX / VC_PAGE);
    vc_epoch++;
    st_defaults();
}

// [XCDE] audit: state the game sets that this renderer does not apply (or applies approximately), logged once per
// distinct message as "[audit] ...". The class behind most graphics bugs so far (ignored logic op, late stencil with
// image stores, dummy storage views, unscaled image coordinates): this makes them visible before a player finds them.
static void audit(const char *fmt, ...) {
    static uint64_t seen[1024];
    static int nseen;
    char msg[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    uint64_t h = 1469598103934665603ull;
    for (const char *q = msg; *q; q++) h = (h ^ (uint8_t)*q) * 1099511628211ull;
    for (int i = 0; i < nseen; i++) if (seen[i] == h) return;
    if (nseen < 1024) seen[nseen++] = h;
    LOG("[audit] %s\n", msg);
}
static uint64_t audit_vs(void) { return st.program ? st.program->stages[0].code_addr : 0; }
static uint64_t audit_fs(void) { return st.program ? st.program->stages[1].code_addr : 0; }

static void texture_info_handle(int stage, ShaderInfo *si, int i, uint64_t h,
                                VkDescriptorImageInfo *out, float sc[2], uint32_t wh[2]) {
    ShaderTexture *st_ = &si->tex[i];
    int slot = ((int)st_->handle_offset - 0x20) / 8;  // 64-bit handles from offset 0x20
    VkImageView view = VK_NULL_HANDLE;
    bool is_snap_view = false;
    VkSampler smp = VK_NULL_HANDLE;
    uint32_t tic = h & 0xFFFFF, tsc = (uint32_t)(h >> 20) & 0xFFF;
    sc[0] = sc[1] = 1;
    wh[0] = wh[1] = 0;
    ti_d16 = false;
    ti_depth = false;
    ti_presented = false;
    ti_alloc[0] = ti_alloc[1] = 0;
    TexBackend *tb = NULL;
    if (h && st.tpool && tic < (uint32_t)st.tpool->count) {
        NvnTexEntry *e = &((NvnTexEntry *)st.tpool->entries)[tic];
        if (e->tex) {
            NvnTexture *read_tex = naliases ? alias_read(e->tex) : e->tex;
            // Per-frame memo: ~2400 lookups per overworld frame recomputed the view (format / range math, cache
            // probe). The first lookup of a frame still runs vk_view (upload check); a view that may have been
            // destroyed (eviction, image re-created) bumps vk_view_gen. LARECOMP_VK_NO_TEX_MEMO=1 disables.
            extern uint32_t vk_view_gen;
            extern uint64_t vk_frame_counter(void);
            extern uint32_t vk_tex_memo_next_frame(const TexBackend *b, uint64_t frame);
            static int nomemo = -1;
            if (nomemo < 0) nomemo = getenv("LARECOMP_VK_NO_TEX_MEMO") != NULL;
            static int guest_rg = -1;
            if (guest_rg < 0) { const char *g = getenv("XCDE_RGATHER_DEPTH"); guest_rg = g && *g == '1'; }
            // [XCDE] Wave 18b + multi-frame TTL: keep memo[2048] at 48 bytes/entry (96 KB total, fits L2).
            static struct { NvnTexture *tex; uint64_t vh; VkImageView view; uint32_t next_frame, gen; float sx, sy; uint8_t type, has_view, is_depth; } memo[2048] __attribute__((aligned(64)));
            uint64_t vh = 0;
            if (e->has_view) {
                uint64_t vw[5];
                memcpy(vw, &e->view, sizeof vw);
                vh = (vw[0] ^ (vw[1] * 0x9E3779B97F4A7C15ull) ^ (vw[2] * 0xC2B2AE3D27D4EB4Full) ^
                      (vw[3] * 0x165667B19E3779F9ull) ^ (vw[4] * 0x27D4EB2F165667C5ull));
            }
            uint64_t frame = vk_frame_counter();
            uint32_t frame32 = (uint32_t)frame;
            uint32_t ms = (uint32_t)((((uintptr_t)e->tex >> 4) ^ vh ^ (uint64_t)st_->type * 0x9E3779B97F4A7C15ull) & 2047);
            if (!nomemo && memo[ms].tex == e->tex && (int32_t)(frame32 - memo[ms].next_frame) < 0 && memo[ms].gen == vk_view_gen &&
                memo[ms].vh == vh && memo[ms].type == st_->type && memo[ms].has_view == e->has_view) {
                view = memo[ms].view;
                sc[0] = memo[ms].sx; sc[1] = memo[ms].sy;
                ti_depth = memo[ms].is_depth != 0;
            } else {
                extern bool vk_view_mismatch;
                vk_view_mismatch = false;
                view = vk_view(read_tex, &e->view, e->has_view, false, st_->type);
                if (vk_view_mismatch && getenv("XCDE_GLITCH_WATCH")) {  // [XCDE] T240: the shader samples a type this texture can't be (black dummy)
                    static int nl;
                    extern uint64_t renderer_present_count(void);
                    if (nl++ < 2000)
                        LOG("[glitch] frame %llu present %llu: stage %d unit %d pool slot %u: shader type %d, texture %llx target %u fmt %#x %ux%ux%u"
                            " (vs %llx fs %llx) - black; slot registered in frame %u, held target %u before%c", (unsigned long long)frame,
                            (unsigned long long)renderer_present_count(), stage, slot, tic, st_->type, (unsigned long long)e->tex->addr, e->tex->target,
                            e->tex->format, e->tex->width, e->tex->height, e->tex->depth, (unsigned long long)audit_vs(), (unsigned long long)audit_fs(),
                            e->reg_frame, e->prev_target, 10);
                }
                if (vk_view_mismatch) dummy_report("tipo incompatible (textura dummy)", stage, slot, tic, st_->type, audit_fs(), e->tex->target, e->tex->format, e->tex->width, e->tex->height);
                if (st_->shadow && e->tex->format == 0x32) {  // [XCDE] a depth compare on D16 (Maxwell rounds the reference first)
                    static int nd16;
                    if (nd16++ < 10) LOG("[vk] depth compare on a D16 texture %ux%u (fs %llx)\n", e->tex->width, e->tex->height,
                                         (unsigned long long)audit_fs());
                }
                renderer_texture_scale(e->tex, &sc[0], &sc[1]);
                ti_depth = !guest_rg && (nvn_fmt_flags(e->tex->format) & 4u) != 0;
                const TexBackend *mb = (const TexBackend *)(read_tex->backend ? read_tex->backend : e->tex->backend);
                memo[ms].tex = e->tex; memo[ms].vh = vh; memo[ms].next_frame = vk_tex_memo_next_frame(mb, frame); memo[ms].gen = vk_view_gen;
                memo[ms].type = (uint8_t)st_->type; memo[ms].has_view = e->has_view; memo[ms].is_depth = (uint8_t)ti_depth;
                memo[ms].sx = sc[0]; memo[ms].sy = sc[1]; memo[ms].view = view;
            }
            wh[0] = e->tex->width; wh[1] = e->tex->height;
            ti_d16 = e->tex->format == 0x32;
            tb = (TexBackend *)(read_tex->backend ? read_tex->backend : e->tex->backend);
            ti_presented = tb && tb->presented;
            ti_alloc[0] = tb ? tb->width : 0;
            ti_alloc[1] = tb ? tb->height : 0;
            {   // [XCDE] frost-zoom diagnosis: samplings of the widened (presented, sx != sy) window texture
                static int tw = -1;
                if (tw < 0) tw = getenv("XCDE_TRACE_WIDE") != NULL;
                if (tw && g_debug_frame && tb && tb->presented && sc[0] != sc[1] && stage != 0) {
                    uint32_t lv = e->has_view && (e->view.setmask & 1) ? e->view.base_level : 0;
                    LOG("[wsamp] stage %d fs %llx slot %d tex %ux%u alloc %ux%u sc %.3f,%.3f lvl %u rt %ux%u vp %.0f %.0f %.0f %.0f\n",
                        stage, (unsigned long long)audit_fs(), slot, e->tex->width, e->tex->height, tb->width, tb->height,
                        sc[0], sc[1], lv,
                        st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->width : 0,
                        st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->height : 0,
                        (double)st.viewport[0][0], (double)st.viewport[0][1], (double)st.viewport[0][2], (double)st.viewport[0][3]);
                }
            }
            for (int k = 0; k < nfeedback; k++)
                if (e->tex == feedback_tex[k] && (st_->type == TEXTYPE_2D || st_->type == TEXTYPE_2D_ARRAY)) {
                    view = feedback_view[k];
                    if (st_->type == TEXTYPE_2D_ARRAY) view = vk_dummy_view(TEXTYPE_2D_ARRAY);  // (2D snapshot as array: rare)
                    else is_snap_view = (view != VK_NULL_HANDLE);
                }
        }
    }
    if (h && st.spool && tsc < (uint32_t)st.spool->count) {
        static int bias_all = -1;
        if (bias_all < 0) { const char *e = getenv("XCDE_TMP_LOD_BIAS_ALL"); bias_all = e && atoi(e) != 0; }
        bool lod_bias = xcde_sampler_wants_lod_bias(tb != NULL, tb && tb->gpu_owned, tb && tb->presented,
                                                    tb ? tb->levels : 0, bias_all != 0);
        smp = vk_sampler(&((NvnSamplerDesc *)st.spool->entries)[tsc], lod_bias);
    }
    if (!view && h && st.tpool && tic < (uint32_t)st.tpool->count && ((NvnTexEntry *)st.tpool->entries)[tic].tex) {
        NvnTexture *t = ((NvnTexEntry *)st.tpool->entries)[tic].tex;
        audit("dummy texture view: stage %d unit %d shader type %d / texture target %u fmt %#x %ux%ux%u levels %u (vs %llx fs %llx)",
              stage, slot, st_->type, t->target, t->format, t->width, t->height, t->depth, t->levels, (unsigned long long)audit_vs(),
              (unsigned long long)audit_fs());
    }
    {   // [XCDE] T240 glitch watch (XCDE_GLITCH_WATCH=1): a texture the shader samples whose pool slot is empty - never
        // registered, or finalized (objects.c nvn_pools_forget_texture) while the game still draws with it. The Switch
        // would read the old descriptor and its memory; here it is the black dummy, for as long as the slot stays so.
        static int gw = -1;
        if (gw < 0) gw = getenv("XCDE_GLITCH_WATCH") ? atoi(getenv("XCDE_GLITCH_WATCH")) : 0;
        if (gw && !view && h && st.tpool && tic < (uint32_t)st.tpool->count && !((NvnTexEntry *)st.tpool->entries)[tic].tex) {
            static int nl;
            if (nl++ < 400)
                LOG("[glitch] frame %llu: stage %d unit %d samples empty pool slot %u (vs %llx fs %llx)\n", (unsigned long long)vk_frame_counter(),
                    stage, slot, tic, (unsigned long long)audit_vs(), (unsigned long long)audit_fs());
        }
    }
    if (!view && h && st.tpool && tic < (uint32_t)st.tpool->count && !((NvnTexEntry *)st.tpool->entries)[tic].tex)
        dummy_report("ranura vacia (textura dummy)", stage, slot, tic, st_->type, audit_fs(), 0, 0, 0, 0);
    if (!view) view = vk_dummy_view(st_->type);
    if (!smp) smp = vk_default_sampler(true);
    VkImageLayout layout = is_snap_view ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                         : (tb && tb->cur_layout ? tb->cur_layout : VK_IMAGE_LAYOUT_GENERAL);  // [XCDE] #7 + optimal layouts
    if (draw_feedback_mask && g_vk.feedback_loop && h && st.tpool && tic < (uint32_t)st.tpool->count) {
        NvnTexture *t = ((NvnTexEntry *)st.tpool->entries)[tic].tex;
        bool snapshot = false;
        for (int k = 0; k < nfeedback; k++) snapshot |= t == feedback_tex[k];
        if (!snapshot && t && t != st.rt.depth)
            for (int k = 0; k < st.rt.ncolor; k++)
                if (st.rt.color[k] == t && (draw_feedback_mask & (1u << k)))
                    layout = VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT;
    }
    if (stage == 1 && draw_hdr_menu_scene && i == draw_hdr_menu_scene_slot) {
        TexBackend *scene = draw_hdr_menu_scene;
        VkComponentMapping identity = {0};
        view = vk_image_view(scene, VK_IMAGE_VIEW_TYPE_2D, scene->format,
                             0, 1, 0, 1, identity, VK_IMAGE_ASPECT_COLOR_BIT);
        layout = scene->cur_layout;
    }
    *out = (VkDescriptorImageInfo){smp, view, layout};
}

static void texture_info(int stage, ShaderInfo *si, int i, VkDescriptorImageInfo *out, float sc[2], uint32_t wh[2]) {
    int slot = ((int)si->tex[i].handle_offset - 0x20) / 8;
    uint64_t handle = (slot >= 0 && slot < 32) ? st.tex[stage][slot] : 0;
    texture_info_handle(stage, si, i, handle, out, sc, wh);
}

// [XCDE] The unsigned-integer storage view of shader texture slot i (SULD/SUST), or the dummy one.
static VkImageView storage_view_for(int stage, ShaderInfo *si, int i, float sc[2]) {
    ShaderTexture *st_ = &si->tex[i];
    // [XCDE] images live in their own table (BindImage): handle word 72 + 2k of the driver constant buffer = image k
    int slot = ((int)st_->handle_offset - 0x120) / 8;
    uint64_t h = (slot >= 0 && slot < 8) ? st.img[stage][slot] : 0;
    uint32_t tic = h & 0xFFFFF;
    VkImageView v = VK_NULL_HANDLE;
    if (h && st.tpool && tic < (uint32_t)st.tpool->count) {
        NvnTexEntry *e = &((NvnTexEntry *)st.tpool->entries)[tic];
        if (e->tex) {
            NvnTexture *t = naliases ? alias_read(e->tex) : e->tex;
            v = vk_storage_view(t);
            if (v && sc) renderer_texture_scale(t, &sc[0], &sc[1]);  // [XCDE] T178: its allocation scale (rscale table)
            if (!v) audit("dummy storage view: stage %d image %d fmt %#x %ux%ux%u target %u (vs %llx fs %llx)", stage, slot, t->format,
                          t->width, t->height, t->depth, t->target, (unsigned long long)audit_vs(), (unsigned long long)audit_fs());
            VkFormat vf = vk_format(t->format);
            bool intf = vf == VK_FORMAT_R32_UINT || vf == VK_FORMAT_R32_SINT || vf == VK_FORMAT_R32G32_UINT || vf == VK_FORMAT_R32G32B32A32_UINT ||
                        vf == VK_FORMAT_R8_UINT || vf == VK_FORMAT_R16_UINT || vf == VK_FORMAT_R8G8B8A8_UINT || vf == VK_FORMAT_R16G16_UINT;
            if (st_->image_p && !intf)
                audit("SULD/SUST formatted (P) mode on non-integer image fmt %#x (vk %d): raw bits used (stage %d image %d, vs %llx fs %llx)",
                      t->format, (int)vf, stage, slot, (unsigned long long)audit_vs(), (unsigned long long)audit_fs());
        }
    }
    return v ? v : vk_dummy_storage_view();
}

// Writes the descriptor set of one stage. gx..gz: compute group counts (driver constants).
// pre_ii: texture descriptors already resolved by the caller (draw: fragment textures, needed earlier for the
// viewport decision), or NULL.
static float g_mirror_w;  // mirror mode's composite: its render target width (rscale[65].x; 0 otherwise)

static void hr_decide(ShaderInfo *fi) {
    static int off = -1;
    if (off < 0) { const char *e = getenv("XCDE_HALFRES_GRID"); off = e && *e == '0'; }
    g_hr.on = g_hr.vs_hit = false;
    if (off || !fi) return;
    for (int i = 0; i < fi->ntex && i < 64; i++) {
        if (!fi->tex[i].scaled_gather) continue;
        VkDescriptorImageInfo ii; float sc[2]; uint32_t wh[2];
        texture_info(1, fi, i, &ii, sc, wh);
        if ((sc[0] != 1 || sc[1] != 1) && wh[0] > 1 && wh[1] > 1 && !ti_depth) {
            g_hr.on = true; g_hr.w = wh[0]; g_hr.h = wh[1]; g_hr.sx = sc[0]; g_hr.sy = sc[1];
            return;
        }
    }
}

// [XCDE] #96: a constant row is the half-res grid (w, h, 1/w, 1/h) of this draw's gathered texture
static bool hr_row(const float *f) {
    return f[0] == (float)g_hr.w && f[1] == (float)g_hr.h && fabsf(f[2] * (float)g_hr.w - 1.0f) < 1e-5f &&
           fabsf(f[3] * (float)g_hr.h - 1.0f) < 1e-5f;
}

// [XCDE] #96: a copy of the buffer with its half-res grid rows scaled, or a null span when it has none
static VkSpan hr_patch(int stage, const void *src, uint64_t have, uint64_t size) {
    const float *f = (const float *)src;
    uint64_t rows = have / 16, r = 0;
    if (rows > 64) rows = 64;  // (the first 1 KB: the scan runs for every draw that gathers a scaled texture)
    // [XCDE] Pack (float)g_hr.w and (float)g_hr.h into one 64-bit bit pattern: both are positive integers > 1 so
    // IEEE-754 equality is exact bit equality (1 integer cmp instead of 2 FP ucomiss + 4 branches per 16 B row).
    float fw = (float)g_hr.w, fh = (float)g_hr.h;
    uint32_t wb, hb;
    memcpy(&wb, &fw, 4);
    memcpy(&hb, &fh, 4);
    uint64_t wh_bits = (uint64_t)wb | ((uint64_t)hb << 32);
    for (; r < rows; r++) {
        uint64_t pair;
        memcpy(&pair, f + 4 * r, 8);
        if (pair == wh_bits && fabsf(f[4 * r + 2] * fw - 1.0f) < 1e-5f && fabsf(f[4 * r + 3] * fh - 1.0f) < 1e-5f)
            break;
    }
    if (r == rows) return (VkSpan){0};
    if (stage == 0) g_hr.vs_hit = true;
    VkSpan s = vk_transient(size, 256);
    memcpy(s.ptr, src, have);
    if (size > have) memset((uint8_t *)s.ptr + have, 0, size - have);
    float *d = (float *)s.ptr, W = fw * g_hr.sx, H = fh * g_hr.sy, invW = 1.0f / W, invH = 1.0f / H;
    // [XCDE] Read from cached guest RAM `f`, never from write-combined VRAM `d` (`s.ptr`).
    for (; r < rows; r++) {
        uint64_t pair;
        memcpy(&pair, f + 4 * r, 8);
        if (pair == wh_bits && fabsf(f[4 * r + 2] * fw - 1.0f) < 1e-5f && fabsf(f[4 * r + 3] * fh - 1.0f) < 1e-5f) {
            d[4 * r] = W; d[4 * r + 1] = H; d[4 * r + 2] = invW; d[4 * r + 3] = invH;
        }
    }
    static int nlog, trace_hr = -1;
    if (trace_hr < 0) trace_hr = getenv("XCDE_TRACE_HALFRES") != NULL;
    if (nlog < 8 && trace_hr) {
        nlog++;
        LOG("[halfres] fs %016llx: grid %ux%u -> %gx%g\n", (unsigned long long)g_cur_fs_hash, g_hr.w, g_hr.h, W, H);
    }
    return s;
}

static VkDescriptorSet stage_set_ex(Prog *p, VkDescriptorSetLayout layout, uint32_t set, int stage, ShaderInfo *si, const float *rscale_row0,
                                    const float tint[8], uint32_t gx, uint32_t gy, uint32_t gz, const VkDescriptorImageInfo *pre_ii,
                                    VkCommandBuffer push_cb, VkPipelineBindPoint push_bp) {
    // [XCDE] Wave 16: defer 64-byte VkWriteDescriptorSet construction until push or desc_fast miss,
    // and hash descriptors inline while collecting bi[]/ii[].
    VkDescriptorBufferInfo bi[MAX_BIND];
    VkDescriptorImageInfo ii[MAX_BIND];
    uint32_t b_bind[MAX_BIND];
    VkDescriptorType b_type[MAX_BIND];
    int n = 0;
    int sg = stage == 1 ? 1 : 0;
    float rs[130][4];  // [65 + unit]: 16:9 box map; [129]: bloom reduction flag.
                       // Keep below 0x1000 bytes for copy_dedupe.
    const bool do_push = (push_cb != VK_NULL_HANDLE && p->push_set == (int)set);
    uint64_t lid = (uint64_t)(uintptr_t)layout;
    uint64_t h1 = lid ^ 1469598103934665603ull;
    uint64_t h2 = (lid * 0x9E3779B97F4A7C15ull);
    const uint8_t *idxs = p->set_bind_idx[set];
    int cnt = p->set_bind_cnt[set];
    for (int k = 0; k < cnt; k++) {
        VkBindingInfo *b = &p->binds[idxs[k]];
        VkDescriptorType bt = b->type;
        uint32_t bb = b->binding;
        if (bt == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && bb >= 32) {
            int ti = (int)bb - 32;
            float sc[2]; uint32_t wh[2];
            if (ti < si->ntex && pre_ii && ti < 64) { ii[n] = pre_ii[ti]; sc[0] = tex_sc[sg][ti][0]; sc[1] = tex_sc[sg][ti][1]; wh[0] = tex_wh[sg][ti][0]; wh[1] = tex_wh[sg][ti][1]; }
            else if (ti < si->ntex) { texture_info(stage, si, ti, &ii[n], sc, wh); if (ti < 64) { tex_d16[sg][ti] = ti_d16; tex_depth[sg][ti] = ti_depth; tex_presented[sg][ti] = ti_presented; tex_alloc[sg][ti][0] = ti_alloc[0]; tex_alloc[sg][ti][1] = ti_alloc[1]; } }
            else { ii[n] = (VkDescriptorImageInfo){vk_default_sampler(true), vk_dummy_view(TEXTYPE_2D), VK_IMAGE_LAYOUT_GENERAL}; sc[0] = sc[1] = 1; wh[0] = wh[1] = 0; if (ti < 64) { tex_d16[sg][ti] = 0; tex_depth[sg][ti] = 0; tex_presented[sg][ti] = 0; } }
            if (ti < 64) {
                tex_sc[sg][ti][0] = sc[0]; tex_sc[sg][ti][1] = sc[1];
                tex_wh[sg][ti][0] = wh[0]; tex_wh[sg][ti][1] = wh[1];
            }
            {
                uint64_t k0 = ((uint64_t)bb << 32) | (uint32_t)bt;
                uint64_t m0 = k0 ^ ((uint64_t)(uintptr_t)ii[n].sampler * 0x9E3779B97F4A7C15ull);
                uint64_t m1 = (uint64_t)(uintptr_t)ii[n].imageView ^ ((uint64_t)ii[n].imageLayout * 0xBF58476D1CE4E5B9ull);
                h1 = (h1 ^ m0) * 1099511628211ull;
                h2 = (h2 ^ m1) * 0x94D049BB133111EBull;
            }
        } else if (bt == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE && bb >= 100) {  // [XCDE] SULD/SUST
            int ti = (int)bb - 100;
            float sc[2] = {1, 1};
            ii[n] = (VkDescriptorImageInfo){VK_NULL_HANDLE, ti < si->ntex ? storage_view_for(stage, si, ti, sc) : vk_dummy_storage_view(),
                                            VK_IMAGE_LAYOUT_GENERAL};
            if (ti < 64) { tex_sc[sg][ti][0] = sc[0]; tex_sc[sg][ti][1] = sc[1]; tex_d16[sg][ti] = 0; tex_depth[sg][ti] = 0; tex_presented[sg][ti] = 0; }  // [XCDE] T178
            {
                uint64_t k0 = ((uint64_t)bb << 32) | (uint32_t)bt;
                uint64_t m0 = k0;
                uint64_t m1 = (uint64_t)(uintptr_t)ii[n].imageView ^ ((uint64_t)ii[n].imageLayout * 0xBF58476D1CE4E5B9ull);
                h1 = (h1 ^ m0) * 1099511628211ull;
                h2 = (h2 ^ m1) * 0x94D049BB133111EBull;
            }
        } else if (bt == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && set == 1 && bb == 21) {
            // [HDR experiment] Per-draw controls keep the HDR tone-map sliders live without
            // recompiling the guest program or invalidating its graphics pipeline.
            const float hdr_values[12] = {
                (float)g_settings.hdr_paper_white_nits, (float)g_settings.hdr_peak_nits,
                (float)g_settings.hdr_ui_nits, g_vk.hdr_output && (!(hdr_portrait_target() || hdr_equipment_grade()) || vk_hdr_float_hud_supported())
                    ? (float)g_settings.hdr_tonemapper : -1.0f,
                1.0f, g_settings.hdr_saturation_percent / 100.0f,
                g_settings.hdr_gamma_percent / 100.0f,
                draw_hdr_portrait && pass_hdr_hud &&
                    pass_hdr_hud->format == VK_FORMAT_R16G16B16A16_SFLOAT ? 1.0f : 0.0f,
                draw_hdr_menu_blur != 0,
                (draw_hdr_menu_blur & 1) != 0,
                (draw_hdr_menu_blur & 2) != 0,
                (draw_hdr_menu_blur & 4) != 0 || (draw_hdr_vision_white && !pass_hdr_hud) || draw_hdr_save_thumbnail,
            };
            bi[n] = ubo_span(vk_transient_copy(hdr_values, sizeof hdr_values, 16), sizeof hdr_values);
            {
                uint64_t k0 = ((uint64_t)bb << 32) | (uint32_t)bt;
                uint64_t m0 = k0 ^ ((uint64_t)(uintptr_t)bi[n].buffer * 0x9E3779B97F4A7C15ull);
                uint64_t m1 = bi[n].offset ^ (bi[n].range * 0xBF58476D1CE4E5B9ull);
                h1 = (h1 ^ m0) * 1099511628211ull;
                h2 = (h2 ^ m1) * 0x94D049BB133111EBull;
            }
        } else if (bt == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && bb < 17) {
            bi[n] = cbuf_info(stage, si, (int)bb, gx, gy, gz);
            {
                uint64_t k0 = ((uint64_t)bb << 32) | (uint32_t)bt;
                uint64_t m0 = k0 ^ ((uint64_t)(uintptr_t)bi[n].buffer * 0x9E3779B97F4A7C15ull);
                uint64_t m1 = bi[n].offset ^ (bi[n].range * 0xBF58476D1CE4E5B9ull);
                h1 = (h1 ^ m0) * 1099511628211ull;
                h2 = (h2 ^ m1) * 0x94D049BB133111EBull;
            }
        } else if (bt == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
            bi[n] = bb == GFAST_BUFFER_INDEX ? gfast_info() : gmem_shader_info();
            {
                uint64_t k0 = ((uint64_t)bb << 32) | (uint32_t)bt;
                uint64_t m0 = k0 ^ ((uint64_t)(uintptr_t)bi[n].buffer * 0x9E3779B97F4A7C15ull);
                uint64_t m1 = bi[n].offset ^ (bi[n].range * 0xBF58476D1CE4E5B9ull);
                h1 = (h1 ^ m0) * 1099511628211ull;
                h2 = (h2 ^ m1) * 0x94D049BB133111EBull;
            }
        } else {
            continue;  // rscale / tint: written below, once the textures (and their scales) are known
        }
        b_bind[n] = bb;
        b_type[n] = bt;
        n++;
    }
    if (p->set_has_special[set]) for (int k = 0; k < cnt; k++) {
        VkBindingInfo *b = &p->binds[idxs[k]];
        if (b->type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
            (b->binding != 18 && b->binding != 19 && b->binding != GMAP_BUFFER_INDEX && b->binding != XFB_PARAM_INDEX)) continue;
        if (b->binding == XFB_PARAM_INDEX) {  // [XCDE] T134: transform feedback placement (draw_)
            bi[n] = ubo_span(vk_transient_copy(g_xfbp, sizeof g_xfbp, 256), sizeof g_xfbp);
        } else if (b->binding == GMAP_BUFFER_INDEX) {  // (compute) this dispatch's fast-copy table: gfast_prepare
            bi[n] = ubo_span(vk_transient_copy(gmap_tab, sizeof gmap_tab, 256), sizeof gmap_tab);
        } else if (b->binding == 18) {
            int ntex = si->ntex < 64 ? si->ntex : 64;
            bool need_wide = (stage == 1 && g_draw_wide_remap) || g_mirror_w != 0.0f;
            bool bloom = stage == 1 && (p->bloom_downsample || p->bloom_prefilter || p->bloom_tent);
            uint64_t layout_sz = bloom ? sizeof rs : 129 * sizeof rs[0];
            uint64_t active_sz = (need_wide || bloom) ? layout_sz : (uint64_t)(1 + ntex) * sizeof rs[0];
            if (need_wide || bloom) memset(rs, 0, active_sz);
            bool enhanced_bloom = bloom && xcde_graphics_bloom_enhanced();
            if (bloom && p->bloom_tent) {
                // [XCDE] T284: Apply the fixed tuning only to Enhanced Bloom.
                rs[129][0] = enhanced_bloom ? enhanced_bloom_horizontal_spread : 1.0f;
                rs[129][1] = enhanced_bloom ? enhanced_bloom_blur_radius : 1.0f;
                if (enhanced_bloom)
                    rs[129][2] = p->bloom_combine ? enhanced_bloom_combine_spread : 1.0f;
                rs[129][3] = enhanced_bloom ? enhanced_bloom_vertical_spread : 1.0f;
            }
            if (bloom && p->bloom_prefilter)
                rs[129][0] = vk_bloom_half_res() && st.rt.ncolor == 1 && st.rt.color[0] &&
                             st.rt.color[0]->backend && ((TexBackend *)st.rt.color[0]->backend)->bloom_target;
            if (enhanced_bloom && p->bloom_downsample && st.rt.ncolor == 1 && st.rt.color[0]) {
                // Compare guest sizes: render scaling caps can differ across the pyramid.
                uint32_t mip = st.rt.has_cview[0] && (st.rt.cview[0].setmask & 1) ? st.rt.cview[0].base_level : 0;
                uint32_t dw = level_extent(st.rt.color[0]->width, mip);
                uint32_t dh = level_extent(st.rt.color[0]->height, mip);
                uint32_t sw = tex_wh[sg][0][0], sh = tex_wh[sg][0][1];
                rs[129][0] = sw > dw && sh > dh;
                if (rs[129][0] && si->ntex) {
                    NvnTexture *src = shader_texture_object(1, &si->tex[0]);
                    float reference[2] = {0};
                    if (src) vk_bloom_reference_extent(src, reference);
                    rs[129][1] = reference[0];
                    rs[129][3] = reference[1];
                }
                // This shader also performs the same-size blurs between reductions.
                if (sw == dw && sh == dh) {
                    rs[129][1] = enhanced_bloom_horizontal_spread;
                    rs[129][3] = enhanced_bloom_vertical_spread;
                }
            }
            if (rscale_row0) memcpy(rs[0], rscale_row0, 16);
            else { rs[0][0] = 1.0f; rs[0][1] = 1.0f; rs[0][2] = 0.0f; rs[0][3] = 0.0f; }
            for (int t = 0; t < ntex; t++) {
                rs[1 + t][0] = tex_sc[sg][t][0]; rs[1 + t][1] = tex_sc[sg][t][1]; rs[1 + t][2] = tex_d16[sg][t];
                rs[1 + t][3] = tex_depth[sg][t];  // [XCDE] #96: rgather's depth flag
                if (!tex_depth[sg][t] && rgather_lerp(tex_sc[sg][t])) rs[1 + t][3] = 2;  // [XCDE] #120
                if (stage == 1 && g_hr.on && g_hr.vs_hit && si->tex[t].scaled_gather && tex_wh[sg][t][0] == g_hr.w &&
                    tex_wh[sg][t][1] == g_hr.h && tex_sc[sg][t][0] == g_hr.sx && tex_sc[sg][t][1] == g_hr.sy)
                    rs[1 + t][3] = 1;  // (the half-res grid now runs at its physical size: its own texels)
                if (stage == 1 && g_draw_wide_remap && tex_presented[sg][t] &&
                    tex_sc[sg][t][0] != tex_sc[sg][t][1] && tex_alloc[sg][t][0] && tex_alloc[sg][t][1]) {
                    float u = fminf(tex_sc[sg][t][0], tex_sc[sg][t][1]);
                    float aw = (float)tex_alloc[sg][t][0], ah = (float)tex_alloc[sg][t][1];
                    rs[65 + t][0] = (float)tex_wh[sg][t][0] * u / aw;
                    rs[65 + t][1] = (float)tex_wh[sg][t][1] * u / ah;
                    rs[65 + t][2] = (aw - (float)tex_wh[sg][t][0] * u) * 0.5f / aw;
                    rs[65 + t][3] = (ah - (float)tex_wh[sg][t][1] * u) * 0.5f / ah;
                }
            }
            if (g_mirror_w && !(stage == 1 && g_draw_wide_remap && tex_presented[sg][0] && tex_sc[sg][0][0] != tex_sc[sg][0][1]))
                rs[65][0] = g_mirror_w;
            bi[n] = ubo_span(copy_dedupe_prefix(sg ? DEDUPE_RSCALE_F : DEDUPE_RSCALE_V, rs, active_sz, layout_sz, 256), layout_sz);
        } else {
            float zero[8] = {0};
            bi[n] = ubo_span(copy_dedupe(DEDUPE_TINT, tint ? tint : zero, 32, 256), 32);
        }
        b_bind[n] = b->binding;
        b_type[n] = b->type;
        {
            uint64_t k0 = ((uint64_t)b->binding << 32) | (uint32_t)b->type;
            uint64_t m0 = k0 ^ ((uint64_t)(uintptr_t)bi[n].buffer * 0x9E3779B97F4A7C15ull);
            uint64_t m1 = bi[n].offset ^ (bi[n].range * 0xBF58476D1CE4E5B9ull);
            h1 = (h1 ^ m0) * 1099511628211ull;
            h2 = (h2 ^ m1) * 0x94D049BB133111EBull;
        }
        n++;
    }
    if (do_push) {
        if (n) {
            if (push_bp == VK_PIPELINE_BIND_POINT_GRAPHICS && ss_on && ss.push_known &&
                ss.push_layout == p->layout && ss.descriptor_layout == p->layout &&
                ss.push_set == set && ss.push_n == (uint32_t)n &&
                ss.push_h1 == h1 && ss.push_h2 == h2) {
                metric_desc_hits++;
                return VK_NULL_HANDLE;
            }
            q_vkCmdPushDescriptorSetCompact(g_vk.cmd_push_descriptor_set, push_cb, push_bp, p->layout, set, (uint32_t)n,
                                            b_bind, b_type, bi, ii);
            if (push_bp == VK_PIPELINE_BIND_POINT_GRAPHICS) {
                ss.push_known = 1;
                ss.push_layout = p->layout;
                ss.push_set = set;
                ss.push_n = (uint32_t)n;
                ss.push_h1 = h1;
                ss.push_h2 = h2;
            }
            metric_desc_updates++;
        }
        return VK_NULL_HANDLE;
    }
    h2 ^= ((uint64_t)n * 0xBF58476D1CE4E5B9ull);
    h1 ^= (h2 >> 29);
    h2 ^= (h1 >> 31);
    static int desc_cache_on = -1;
    if (desc_cache_on < 0) { const char *ov = getenv("XCDE_DESCRIPTOR_CACHE"); desc_cache_on = !ov || atoi(ov) != 0; }
    bool enabled = desc_cache_on != 0;
    uint32_t seq32 = (uint32_t)vk_pending_seq();
    unsigned slot = (unsigned)(h1 ^ (h1 >> 32)) & (DESC_FAST_SETS - 1);
    if (enabled) {
        for (int way = 0; way < 2; way++) {
            DescFastEntry *e = &desc_fast[slot][way];
            if (e->h1 == h1 && e->h2 == h2 && e->seq == seq32 && e->count == (uint32_t)n && e->handle) {
                metric_desc_hits++;
                return e->handle;
            }
        }
    }
    VkDescriptorSet ds = vk_alloc_set(layout);
    if (n) {
        VkWriteDescriptorSet w[MAX_BIND];
        for (int i = 0; i < n; i++) {
            VkDescriptorType bt = b_type[i];
            bool is_img = (bt == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || bt == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
            w[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = b_bind[i],
                                          .descriptorCount = 1, .descriptorType = bt,
                                          .pImageInfo = is_img ? &ii[i] : NULL, .pBufferInfo = is_img ? NULL : &bi[i]};
        }
        vkUpdateDescriptorSets(g_vk.dev, (uint32_t)n, w, 0, NULL);
        metric_desc_updates++;
    }
    if (enabled) {
        int way = (desc_fast[slot][0].seq != seq32) ? 0
                : (desc_fast[slot][1].seq != seq32) ? 1
                : (desc_fast_rr[slot]++ & 1);
        desc_fast[slot][way] = (DescFastEntry){.h1 = h1, .h2 = h2, .handle = ds, .seq = seq32, .count = (uint32_t)n};
    }
    return ds;
}
static inline VkDescriptorSet stage_set(Prog *p, VkDescriptorSetLayout layout, uint32_t set, int stage, ShaderInfo *si, const float *rscale_row0,
                                        const float tint[8], uint32_t gx, uint32_t gy, uint32_t gz, const VkDescriptorImageInfo *pre_ii) {
    return stage_set_ex(p, layout, set, stage, si, rscale_row0, tint, gx, gy, gz, pre_ii, VK_NULL_HANDLE, VK_PIPELINE_BIND_POINT_GRAPHICS);
}

// ================================================================== compute
typedef struct { Prog p; ShaderInfo *si; VkPipeline pipe; uint32_t local[3]; } CsProg;

static void build_compute(void *arg) {
    CsProg *cp = arg;
    size_t n = 0;
    uint32_t *spv = vk_glsl_to_spirv(cp->si->msl, STAGE_COMPUTE, "cs", &n);
    if (!spv) { atomic_store(&cp->p.state, 2); return; }
    cp->p.nbinds = vk_reflect(spv, n, cp->p.binds, MAX_BIND);
    VkShaderModule m = vk_module(spv, n);
    free(spv);
    cp->p.layout = make_layout(&cp->p, 1, VK_SHADER_STAGE_COMPUTE_BIT, 0);
    VkSpecializationMapEntry me[3] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}};
    VkSpecializationInfo spec = {3, me, 12, cp->local};
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main",
                                                .pSpecializationInfo = &spec},
                                      .layout = cp->p.layout};
    VkResult r = vkCreateComputePipelines(g_vk.dev, g_vk.pcache, 1, &ci, NULL, &cp->pipe);
    atomic_fetch_add(&stat_compiles, 1);
    atomic_store(&cp->p.state, r == VK_SUCCESS ? 1 : 2);
    if (r != VK_SUCCESS) LOG("[compute] pipeline failed: %d\n", r);
}

static struct CsEnt { uint64_t addr; CsProg *cp; } g_cs_tab[256];  // compute programs by code address

static CsProg *compute_program(NvnProgram *np) {
    NvnShaderStage *ss = &np->stages[5];
    if (!ss->code_addr) return NULL;
    struct CsEnt *tab = g_cs_tab;
    int n = g_cs_n;
    for (int i = 0; i < n; i++) if (tab[i].addr == ss->code_addr) return tab[i].cp;
    CsProg *cp = calloc(1, sizeof *cp);
    if (n < 256) { tab[n].addr = ss->code_addr; tab[n].cp = cp; g_cs_n = n + 1; }
    maxwell_gmem_base = HEAP_BASE;
    maxwell_gmem_size = HEAP_MAX;
    ShaderKey k = {0};
    k.glsl = 1;
    xlat_lock();
    cp->si = maxwell_translate((const uint8_t *)(uintptr_t)nvn_stage_code(ss), ss->const_offset ? ss->const_offset : 0x10000, STAGE_COMPUTE, &k);
    xlat_unlock();
    cp->p.vi = cp->si;
    if (!cp->si->msl) {
        LOG("[compute] translate failed: %s (code %llx)\n", cp->si->error, (unsigned long long)ss->code_addr);
        atomic_store(&cp->p.state, 2);
        return cp;
    }
    for (int i = 0; i < 3; i++) {
        cp->local[i] = ss->control ? *(const uint32_t *)(ss->control + 0x748 + 4 * i) : 1;
        if (!cp->local[i]) cp->local[i] = 1;
    }
    save_glsl(cp->si->msl, ss->code_addr, "cs");
    run_job_urgent(build_compute, cp);
    return cp;
}

static void dispatch_compute(uint32_t gx, uint32_t gy, uint32_t gz) {
    snap_reason = "compute"; snapshots_invalidate(NULL);
    static int trace_cs = -1, log_cs_sbuf = -1;
    if (trace_cs < 0) trace_cs = getenv("XCDE_TRACE_CS") != NULL;
    if (log_cs_sbuf < 0) log_cs_sbuf = getenv("LARECOMP_LOG_CS_SBUF") != NULL;
    if (trace_cs) {  // [XCDE] every compute dispatch the game issues, once per shader: is it skipped, and why
        static uint64_t seen[64]; static int ns;
        uint64_t a = st.program ? st.program->stages[5].code_addr : 0;
        bool dup = false;
        for (int i = 0; i < ns; i++) dup |= seen[i] == a;
        if (!dup && ns < 64) { seen[ns++] = a; LOG("[cs] game dispatch cs %llx %ux%ux%u program %p\n", (unsigned long long)a, gx, gy, gz, (void *)st.program); }
    }
    if (!st.program || !gx || !gy || !gz) return;
    CsProg *cp = compute_program(st.program);
    // Compute writes are not replayed; a cold pipeline must finish before this dispatch.
    if (!cp || !wait_ready(&cp->p.state, cp)) {
        if (trace_cs) {
            static int n; if (n++ < 20) LOG("[cs] dispatch skipped: cp %p state %d\n", (void *)cp, cp ? (int)atomic_load(&cp->p.state) : -9);
        }
        SKIPPED();
        return;
    }
    {   // LARECOMP_SKIP_CS=<code address hex> (debug): skip that compute shader's dispatches, to see what it does
        static uint64_t skip = ~0ull;
        if (skip == ~0ull) { const char *e = getenv("LARECOMP_SKIP_CS"); skip = e ? strtoull(e, NULL, 16) : 0; }
        if (skip && st.program->stages[5].code_addr == skip) { SKIPPED(); return; }
    }
    if (cp->si->uses_gmem && log_cs_sbuf) {  // (debug) the storage buffers bound to gmem dispatches
        static uint64_t seen_cs[16];
        static int seen_n[16];
        int k = 0;
        while (k < 15 && seen_cs[k] && seen_cs[k] != st.program->stages[5].code_addr) k++;
        seen_cs[k] = st.program->stages[5].code_addr;
        if (seen_n[k]++ < 24) {
            LOG("[cs] %llx %ux%ux%u:", (unsigned long long)st.program->stages[5].code_addr, gx, gy, gz);
            for (int i = 0; i < 16; i++)
                if (st.sbuf[5][i].addr) LOG(" sb%d %llx+%llx", i, (unsigned long long)st.sbuf[5][i].addr, (unsigned long long)st.sbuf[5][i].size);
            LOG("\n");
        }
    }
    vk_end_pass();
    for (int i = 0; i < cp->si->ntex; i++) {  // [XCDE] T192 (as in draw_)
        if (!cp->si->tex[i].is_image) continue;
        NvnTexture *t = shader_texture_object(5, &cp->si->tex[i]);
        if (t && naliases) t = alias_read(t);
        if (t) vk_tex_add_storage(t, vk_cmd());
    }
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    gp_mark(cb, "dispatch %ux%ux%u (local %ux%ux%u) cs %llx gmem %d", gx, gy, gz, cp->local[0], cp->local[1], cp->local[2],
            (unsigned long long)st.program->stages[5].code_addr, cp->si->uses_gmem);
    dl_note("dispatch %ux%ux%u cs %llx gmem %d", gx, gy, gz, (unsigned long long)st.program->stages[5].code_addr, cp->si->uses_gmem);
    nfeedback = 0;
    if (ct_on()) {
        LOG("[ct] dispatch cs %llx %ux%ux%u | tex", (unsigned long long)st.program->stages[5].code_addr, gx, gy, gz);
        for (int i = 0; i < cp->si->ntex; i++) {
            NvnTexture *t = shader_texture_object(5, &cp->si->tex[i]);
            if (t) LOG(" %s%p/%#x", cp->si->tex[i].is_image ? "I:" : "", (void *)t, t->format);
        }
        LOG("\n");
    }
    if (cp->si->uses_gmem && __builtin_expect(cw_novr != 0 || cw_npend != 0, 0)) {
        cw_new_frame();
        for (int k = 0; k < 16; k++) {
            uint64_t a = st.sbuf[5][k].addr, n = st.sbuf[5][k].size;
            if (!a || !n) continue;
            if (cp->si->uses_gmem_store) {
                gw_spill_overlapping(a, a + n, false);  // (#337)
                cw_invalidate_gpu_write(a, a + n, st.program->stages[5].code_addr);
            }
            else cw_publish_overlapping(a, a + n);
        }
    }
    if (cp->si->uses_gmem_map) gfast_prepare(cb);
    g_draw_wide_remap = 0;  // [XCDE] frost fix: compute dispatches have no wide-box verdict (and don't read the box rows)
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cp->pipe);
    if (cp->p.push_set == 0) {
        stage_set_ex(&cp->p, cp->p.set_layout[0], 0, 5, cp->si, NULL, NULL, gx, gy, gz, NULL, cb, VK_PIPELINE_BIND_POINT_COMPUTE);
    } else {
        VkDescriptorSet ds = stage_set(&cp->p, cp->p.set_layout[0], 0, 5, cp->si, NULL, NULL, gx, gy, gz, NULL);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cp->p.layout, 0, 1, &ds, 0, NULL);
    }
    vkCmdDispatch(cb, gx, gy, gz);
    if (gpu_draw_cull && cp->si->uses_gmem_store) cull_note_write(sub(), (Range){0});
    if (cp->si->uses_gmem_map && cp->si->uses_gmem_store) gfast_finish(cb);
    if (cp->si->uses_gmem_store) {
        gw_note_gpu_store_stage(5);
        vc_mark_sbufs(5);
        if (nwant || nxsh) xsh_stored(5, (Range){0}, false, false);
        atomic_store(&host_read_pending, true);
    }
    gmem_stage_finish(cp->si->uses_gmem_store);
    stat_dispatches++;
}

// ================================================================== draws
static void debug_draw(Prog *pr, CmdRec *r, bool indexed);
static void hdr_raw_arm_draw(Prog *pr);

// Quads / fans / polygons as a 32-bit triangle index list.
static uint32_t *expand_indices(uint32_t mode, uint32_t count, const void *indices, int itype, uint32_t first, uint32_t *out_count) {
    uint32_t tris = mode == 7 ? count / 4 * 2 : count >= 3 ? count - 2 : 0;
    // T260: render-thread scratch; the caller copies it before the next expansion. Never read back WC GPU memory.
    static uint32_t *scratch;
    static size_t capacity;
    size_t needed = ((size_t)tris * 3 + 1) * sizeof(uint32_t);
    if (needed > capacity) {
        uint32_t *next = realloc(scratch, needed);
        if (!next) FATAL("[vk] cannot expand %u primitive indices\n", count);
        scratch=next; capacity=needed;
    }
    uint32_t *out=scratch;
    uint32_t n = 0;
#define IDX(i) (indices ? (itype == 0 ? ((const uint8_t *)indices)[i] : itype == 1 ? ((const uint16_t *)indices)[i] : ((const uint32_t *)indices)[i]) : first + (i))
    if (mode == 7) {
        for (uint32_t q = 0; q + 3 < count; q += 4) {
            out[n++] = IDX(q); out[n++] = IDX(q + 1); out[n++] = IDX(q + 2);
            out[n++] = IDX(q); out[n++] = IDX(q + 2); out[n++] = IDX(q + 3);
        }
    } else {
        for (uint32_t i = 1; i + 1 < count; i++) { out[n++] = IDX(0); out[n++] = IDX(i); out[n++] = IDX(i + 1); }
    }
#undef IDX
    *out_count = n;
    out[n]=0; // copied padding is initialized too
    return out;
}

static bool topology(uint32_t mode, VkPrimitiveTopology *t, uint8_t *cls) {
    switch (mode) {
    case 0: *t = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; *cls = 0; return true;
    case 1: *t = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; *cls = 1; return true;
    case 3: *t = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; *cls = 1; return true;
    case 4: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; *cls = 2; return true;
    case 5: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; *cls = 2; return true;
    default: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; *cls = 2; return false;
    }
}

// [XCDE] T134: transform feedback layout of the bound vertex shader, from its NVN control section (layout read off the
// game's capture shaders: [0x6e8] captured varyings, [0x6dc] stride of buffer 0, [0xdc + i] slot (0x20 + k = output v_k),
// [0x4dc + i] its component count; the varyings are packed in order). false: nothing to capture or a layout we don't know.
static bool xfb_key(ShaderKey *k) {
    const uint8_t *ctl = st.program->stages[0].control;
    if (!ctl) return false;
    uint32_t n = ctl[0x6e8], stride = *(const uint32_t *)(ctl + 0x6dc), sum = 0;
    for (uint32_t i = 0; i < n && i < 16; i++) sum += ctl[0x4dc + i];
    if (!n || n > 16 || !stride || stride > UINT16_MAX || stride % 4 || sum * 4 > stride) {
        static int warned;
        if (!warned++) LOG("[xfb] unsupported capture layout: %u varyings, stride %u (vs %llx)\n", n, stride,
                           (unsigned long long)st.program->stages[0].code_addr);
        return false;
    }
    k->xfb_n = (uint8_t)n;
    k->xfb_stride = (uint16_t)stride;
    for (uint32_t i = 0; i < n; i++) { k->xfb_slot[i] = ctl[0xdc + i]; k->xfb_comps[i] = ctl[0x4dc + i]; }
    return true;
}

static void draw_(CmdRec *r, bool indexed, bool save_thumbnail);
static void writeback_texture(NvnTexture *t);
// [XCDE] T181: is this the save-thumbnail draw (see writeback_texture)? One 320x180 RGBA8 colour target, no depth,
// drawn by the thumbnail fragment program (content hash; other programs draw the title screen's 320x180 slots)
static inline uint64_t fs_head_hash_cached(uint64_t fs) {
    if (!fs) return 0;
    static struct { uint64_t fs, h; } cache[16];
    uint32_t s = (uint32_t)((fs >> 6) & 15);
    if (__builtin_expect(cache[s].fs == fs, 1)) return cache[s].h;
    uint64_t h = hmix(1469598103934665603ull, (const void *)(uintptr_t)(fs + 0x30), 0x200);
    cache[s].fs = fs;
    cache[s].h = h;
    return h;
}
static NvnTexture *thumbnail_target(void) {
    if (st.rt.ncolor != 1 || st.rt.depth || !st.rt.color[0] || !st.program) return NULL;
    NvnTexture *t = st.rt.color[0];
    if (t->width != 320 || t->height != 180 || t->format != 0x25) return NULL;
    uint64_t fs = st.program->stages[1].code_addr;
    uint64_t h = fs_head_hash_cached(fs);
    static uint64_t want = 1;
    if (want == 1) want = getenv("XCDE_THUMB_FS") ? strtoull(getenv("XCDE_THUMB_FS"), NULL, 16) : 0xb515bb7fd9974090ull;
    static int logged;
    if (getenv("XCDE_THUMB_LOG") && renderer_present_count() >= strtoull(getenv("XCDE_THUMB_LOG"), NULL, 10) && logged++ < 2000) LOG("[t181] 320x180 draw frame %llu fs hash %016llx\n", (unsigned long long)renderer_present_count(), (unsigned long long)h);
    return h == want ? t : NULL;
}
// ================================================================== temporal upscaling (FSR 3.1 / DLSS: temporal.c)
// The game's scene camera, found each frame in the vertex constant buffers by its shape (measured in the meadow: a
// 512-byte buffer, vec4 rows, clip = dot(row, pos): rows 0-2 view (3x4), 3-6 projection (row 6 = 0, 0, -1, 0:
// perspective), 7-10 view-projection = projection x view). The depth attachment of the draws that use it is the scene
// depth. Draws into that depth with the depth test on get the frame's sub-pixel jitter (viewport offset, render pixels).
static uint64_t tmp_frame = ~0ull;
static float tmp_jit[2];
static bool tmp_cam_check(const float *f, TmpCamera *c) {
    if (fabsf(f[24]) > 1e-4f || fabsf(f[25]) > 1e-4f || fabsf(f[26] + 1.0f) > 1e-4f || fabsf(f[27]) > 1e-4f) return false;
    if (fabsf(f[12]) < 0.1f || fabsf(f[17]) < 0.1f) return false;  // (focal lengths)
    for (int i = 0; i < 4; i++)      // rows 7-10 = P (rows 3-6) x V (rows 0-2, then 0 0 0 1)
        for (int j = 0; j < 4; j++) {
            const float *p = f + 12 + i * 4;
            float s = p[0] * f[j] + p[1] * f[4 + j] + p[2] * f[8 + j] + (j == 3 ? p[3] : 0);
            if (fabsf(s - f[28 + i * 4 + j]) > 1e-3f * (1.0f + fabsf(s))) return false;
        }
    memcpy(c->view, f, 12 * 4);
    memcpy(c->proj, f + 12, 16 * 4);
    memcpy(c->viewproj, f + 28, 16 * 4);
    c->ok = true;
    return true;
}
// [XCDE] v12: the camera scan ran up to 14 times per draw (up to ~55k per frame on DLSS/FSR3 machines). The same
// camera UBO address repeats across thousands of consecutive draws: memoize the verdict, reset per present frame.
static bool tmp_cam_is_world(uint64_t addr) {
    enum { N = 128 };
    static struct { uint64_t addr, frame; bool world; } memo[N];
    static int rr;
    uint64_t fr = renderer_present_count();
    uint32_t h = (uint32_t)((addr >> 8) * 2654435761u) & (N - 1);
    if (memo[h].frame == fr && memo[h].addr == addr) return memo[h].world;
    TmpCamera scratch;
    bool w = tmp_cam_check((const float *)(uintptr_t)addr, &scratch);
    memo[h].addr = addr; memo[h].frame = fr; memo[h].world = w;
    (void)rr;
    return w;
}
static bool tmp_dm1 = true;          // the scene draws' NVN depth mode (clip z in [-1, 1])
void vk_tmp_frame_state(const TmpCamera **cam, uint64_t *frame, TexBackend **depth, const float **jit, bool *dm1) {
    *cam = &tmp_cam;
    *frame = tmp_frame;
    *depth = tmp_cam.ok && tmp_frame == renderer_present_count() && tmp_depth_tex ? tmp_depth_tex->backend : NULL;
    *jit = tmp_jit;
    *dm1 = tmp_dm1;
}
// [XCDE] GitHub #29: the scene's depth target has the scene's size and aspect (output_scale_base, at least half of it).
// A world camera bound over another depth target (shadow maps, reflections, a smaller copy) is not the scene's: taking
// it gave the upscalers the wrong camera and jittered the wrong draws.
static bool tmp_scene_like(const NvnTexture *d) {
    extern void output_scale_base(uint32_t *w, uint32_t *h);
    uint32_t bw, bh;
    output_scale_base(&bw, &bh);
    uint64_t w = d->width, h = d->height;
    return w <= bw && h <= bh && w * 2 > bw && h * 2 > bh && w * bh * 100 >= h * bw * 99 && w * bh * 100 <= h * bw * 101;
}
static void tmp_draw(const Prog *pr, float *jx, float *jy) {
    uint64_t fr = renderer_present_count();
    if (fr != tmp_frame) {
        tmp_frame = fr;
        tmp_cam.ok = false;
        tmp_jitter(tmp_jit);
    }
    if (!st.rt.depth) return;
    bool like = tmp_scene_like(st.rt.depth);
    if (!tmp_cam.ok)
        for (int k = 0; k < 14; k++) {
            const Range *u = &st.ubuf[0][k];
            if (u->addr < HEAP_BASE || u->size < 176) continue;
            TmpCamera c = {0};
            if (!tmp_cam_is_world(u->addr) || !tmp_cam_check((const float *)(uintptr_t)u->addr, &c)) continue;
            if (!like) {
                static int nrej;
                if (nrej < 20) {
                    nrej++;
                    LOG("[tmp] frame %llu: camera on a %ux%u depth target: not the scene\n", (unsigned long long)fr,
                        st.rt.depth->width, st.rt.depth->height);
                }
                break;
            }
            tmp_cam = c;
            tmp_depth_tex = st.rt.depth;
            tmp_dm1 = pr->vkey.depth_minus_one;
            tmp_cam_frame = fr;
            break;
        }
    // (the same image: the game draws its prepass and colour passes through different texture objects over one depth)
    TexBackend *db = st.rt.depth->backend, *sb = tmp_depth_tex ? tmp_depth_tex->backend : NULL;
    static int nojit = -1;
    if (nojit < 0) nojit = getenv("XCDE_TMP_NOJITTER") != NULL;  // (tests)
    static int bysize = -1;
    if (bysize < 0) bysize = !getenv("XCDE_TMP_JIT_SAME_IMAGE");
    // (by size: a scene-like target while the scene camera is this frame's or the previous one's - the game may draw
    // into the scene before it binds this frame's camera)
    bool scene = bysize ? like && tmp_cam_frame != ~0ull && tmp_cam_frame + 1 >= fr : sb && db && db->image == sb->image;
    // [XCDE] T213: nothing after the frame's scene composite (the HUD draws with a depth buffer of the scene's size:
    // it was jittered too - the HUD shook once the HUD mask showed it unblended)
    // [XCDE] T260: world geometry drawn WITHOUT the depth test (sky, water, particles, some effects) was never jittered,
    // but the upscaler removes the jitter from the whole image: those pixels shook / flickered. A draw that reads the scene
    // camera's constant buffer is world geometry whatever its depth state (a fullscreen post pass does not read it).
    // XCDE_TMP_JIT_NODEPTH=0 restores the old rule (depth-tested draws only).
    bool world = st.ds[0] != 0;
    if (scene && !world) {
        static int nodepth = -1;
        if (nodepth < 0) { const char *e = getenv("XCDE_TMP_JIT_NODEPTH"); nodepth = !(e && *e == '0'); }
        if (nodepth) {
            for (int k = 0; k < 14 && !world; k++) {
                const Range *u = &st.ubuf[0][k];
                if (u->addr < HEAP_BASE || u->size < 176) continue;
                world = tmp_cam_is_world(u->addr);
            }
        }
    }
    if (scene && world && !nojit && !tmp_hud_started()) {
        *jx = tmp_jit[0]; *jy = tmp_jit[1]; tmp_scene_frame = fr;
        if (pass_dbg_rt && pass_dbg_rt->presented) {
            tmp_presented_scene_frame = fr;
        } else {
            for (int i = 0; i < st.rt.ncolor && i < 8; i++)
                if (st.rt.color[i] && st.rt.color[i]->backend) {
                    TexBackend *rb = (TexBackend *)st.rt.color[i]->backend;
                    if (!rb->presented) rb->tmp_scene_frame = fr;
                }
            if (st.rt.depth && st.rt.depth->backend) {
                TexBackend *db_ = (TexBackend *)st.rt.depth->backend;
                if (!db_->presented) db_->tmp_scene_frame = fr;
            }
        }
    }
    static int tmp_log = -1;
    if (tmp_log < 0) tmp_log = getenv("XCDE_TMP_LOG") != NULL;
    if (tmp_log) {  // (debugging) per frame: draws jittered / scene draws not jittered (after the HUD began) / others
        static uint64_t fr; static int nj, nh, no, nl;
        if (fr != renderer_present_count()) {
            if (fr && nl < 12 && (fr % 60) == 0) { nl++; LOG("[tmp] frame %llu: %d draws jittered, %d scene draws after the HUD began (not jittered), %d others\n", (unsigned long long)fr, nj, nh, no); }
            fr = renderer_present_count(); nj = nh = no = 0;
        }
        if (scene && world) { if (tmp_hud_started()) nh++; else nj++; } else no++;
    }
}

// [XCDE] T181: save / load list thumbnails. Each slot's image is drawn into its 320x180 target by fragment program
// 93ee0aecfbae2ac9, which reads the picture (320x180 RGB) from storage buffer 0 in guest memory; the vertex stage
// offsets the quad by two floats from its storage buffer 2 - (100000, 100000) while the game holds the picture
// back. Both alternate every frame between two buffers per slot; the game loads a .tmb into only one of the two
// (the other keeps a marker: 16 bytes of 0xf3, the rest 0) and never releases the offset, so the list showed an empty
// box on Switch-correct saves (measured: real time, every frame of the load list). Per slot (the n-th such draw of a
// frame) the two picture buffers are paired: the loaded picture is copied into its twin, and a slot whose picture is
// loaded gets the offset (0, 0). XCDE_SLOT_THUMB=0: off.
static bool slot_pic_empty(const uint8_t *p) {  // (the marker - 16 bytes of 0xf3, then zeros - or nothing loaded yet)
    return (p[0] == 0xf3 || p[0] == 0) && p[16] == 0 && p[17] == 0 && p[86400] == 0 && p[86401] == 0 && p[172799] == 0;
}
// [XCDE] T222: pictures the game itself loaded (games/xcde/patches.py hook on its memcpy, game thread): buffer and
// content hash. A buffer holds the game's picture while its contents still hash to what was loaded.
static struct { _Atomic uint64_t addr; uint64_t hash; } thumb_loaded[32];
static _Atomic unsigned thumb_nloaded;
void xcde_thumb_loaded(uint64_t d, uint64_t n) {
    if (n != 320 * 180 * 3 || d < HEAP_BASE) return;
    unsigned i = atomic_fetch_add(&thumb_nloaded, 1) % 32;
    atomic_store(&thumb_loaded[i].addr, 0);
    thumb_loaded[i].hash = hash_words(1469598103934665603ull, (const void *)(uintptr_t)d, n);
    atomic_store(&thumb_loaded[i].addr, d);
}
static bool thumb_is_loaded(uint64_t a, uint64_t h) {  // (h: the buffer's current content hash)
    for (int i = 0; i < 32; i++) if (atomic_load(&thumb_loaded[i].addr) == a && thumb_loaded[i].hash == h) return true;
    return false;
}
static bool thumb_any_loaded(void) { return atomic_load(&thumb_nloaded) != 0; }
static void slot_thumb_fix(void) {
    static int on = -1;
    if (on < 0) on = !(getenv("XCDE_SLOT_THUMB") && *getenv("XCDE_SLOT_THUMB") == '0');
    if (!on || st.rt.ncolor != 1 || st.rt.depth || !st.rt.color[0] || !st.program) return;
    NvnTexture *t = st.rt.color[0];
    if (t->width != 320 || t->height != 180 || t->format != 0x25) return;
    uint64_t fs = st.program->stages[1].code_addr;
    if (!fs || fs_head_hash_cached(fs) != 0x93ee0aecfbae2ac9ull) return;
    uint64_t a = st.sbuf[1][0].addr, off = st.sbuf[0][2].addr;
    const uint64_t sz = 320 * 180 * 3;
    if (a < HEAP_BASE || st.sbuf[1][0].size < sz || off < HEAP_BASE || st.sbuf[0][2].size < 8) return;
    static uint64_t frame = ~0ull;
    static int ord;
    if (renderer_present_count() != frame) { frame = renderer_present_count(); ord = 0; }
    // per slot: its two picture buffers, the frame each was last drawn, its content hash then, and the hash of what
    // this function copied into it (0: the game's own content)
    static uint64_t pair[16][2], seen[16][2], seen_f[16][2], wrote[16][2];
    if (ord >= 16) return;
    int o = ord++;
    int me = pair[o][0] == a ? 0 : pair[o][1] == a ? 1 : -1;
    if (me < 0) {  // (a buffer not seen for this slot: its second one, or a new pair - the list changed)
        if (!pair[o][0] || frame - seen_f[o][0] > 2) me = 0;
        else if (!pair[o][1] || frame - seen_f[o][1] > 2) me = 1;
        else { me = 0; pair[o][1] = 0; }
        pair[o][me] = a; seen[o][me] = 0; wrote[o][me] = 0;
    }
    uint8_t *pa = (uint8_t *)(uintptr_t)a;
    uint64_t b = pair[o][me ^ 1];
    uint64_t ha = hash_words(1469598103934665603ull, pa, sz);
    // [XCDE] T222: the twin is used only while it is this slot's live twin (drawn for it within the last 2 frames)
    // and its picture is complete (unchanged since its own last draw). Before, a pair kept from an earlier list
    // (another menu visit) pointed into memory the game had reused: its contents were copied in - pink / green
    // garbage or black thumbnails until saving rebuilt the list (user shots).
    bool known = thumb_any_loaded();  // (the load hook works: which buffer holds the picture is known, not guessed)
    bool good = known ? thumb_is_loaded(a, ha) || (wrote[o][me] && ha == wrote[o][me]) : !slot_pic_empty(pa);
    if (b && frame - seen_f[o][me ^ 1] <= 2) {
        const uint8_t *pb = (const uint8_t *)(uintptr_t)b;
        uint64_t hb = hash_words(1469598103934665603ull, pb, sz);
        bool stable = hb == seen[o][me ^ 1];
        bool ours = wrote[o][me] && ha == wrote[o][me];  // (what is in this buffer is a copy made here)
        bool b_good = known ? thumb_is_loaded(b, hb) : stable && !slot_pic_empty(pb);
        bool a_mine = known ? !thumb_is_loaded(a, ha) : slot_pic_empty(pa) || ours;
        if (b_good && ha != hb && a_mine) { memcpy(pa, pb, sz); ha = hb; wrote[o][me] = hb; good = true; }
    }
    seen[o][me] = ha; seen_f[o][me] = frame;
    float *xy = (float *)(uintptr_t)off;
    if (good && xy[0] == 100000.0f && xy[1] == 100000.0f) { xy[0] = 0; xy[1] = 0; }
}

// ================================================================== T-SKIN-HOIST
// [XCDE] The character skinning writers (the linear point writers: per-point bone matrices into one of two shared
// 384,000-byte arenas) stay on the GPU, but each run stores into a private slot of the T-CPU-WRITERS snapshot area
// (the top of the imported heap) instead of the shared arena: storage slot 0's base in the driver cbuf points there.
// The arena's readers are already served from that area (cw_override: vertex fetches and storage loads whose binding
// starts in a written window). Since no two runs share bytes any more nothing orders them against each other or
// against earlier readers, so they are recorded into the submission's upload buffer - one attachment-less rendering,
// no barrier between them - which runs before the main buffer and ends with a full barrier. The main buffer never sees
// a writer: no writer pass, no barrier, and the game's barriers around them keep the pass open (T-SKIN-BARRIER).
// A repeat run with the same inputs this frame (T-SKIN-ONCE: the shadow views skin each mesh again) records nothing
// and points the arena at the first run's slot. Inputs written by the GPU (mirrored ranges) fall back to the
// ordinary draw. Off by default since #337: kept faithful to guest memory (gw_merge, gw_spill, windows outliving a
// frame), it no longer gained anything - RX 6900 XT Banquet Hall, 1440p 206.6 vs 207.5 fps, 4K 163.6 vs 170.7 fps
// (hoist on vs off). XCDE_SKIN_HOIST=1 turns it on.
static uint64_t gw_stat_draws, gw_stat_points, gw_stat_dedup, gw_stat_fallback;
static int gw_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("XCDE_SKIN_HOIST"); on = e && atoi(e) != 0; }
    return on;
}
// guest memory GPU draws stored to this frame (storage slot 0 of the store draws left on the GPU, e.g. the morph
// chain): a hoisted writer runs before all of them, so it must not read any of it
#define GW_NWR 1024
static struct { uint64_t lo, hi; } gw_gpu_wr[GW_NWR];
static int gw_ngpu_wr = -1;
static uint64_t gw_gpu_wr_frame = ~0ull;
static void gw_note_gpu_store_range(uint64_t lo, uint64_t hi) {
    if (!lo || hi <= lo) return;
    uint64_t f = renderer_present_count();
    if (f != gw_gpu_wr_frame) { gw_gpu_wr_frame = f; gw_ngpu_wr = 0; }
    if (gw_ngpu_wr > GW_NWR) return;
    for (int q = gw_ngpu_wr - 1; q >= 0; q--) {
        if (gw_gpu_wr[q].lo <= hi && lo <= gw_gpu_wr[q].hi) {
            if (lo < gw_gpu_wr[q].lo) gw_gpu_wr[q].lo = lo;
            if (hi > gw_gpu_wr[q].hi) gw_gpu_wr[q].hi = hi;
            return;
        }
    }
    if (gw_ngpu_wr < GW_NWR) { gw_gpu_wr[gw_ngpu_wr].lo = lo; gw_gpu_wr[gw_ngpu_wr].hi = hi; gw_ngpu_wr++; }
    else gw_ngpu_wr = GW_NWR + 1;  // (overflow: everything counts as written)
}
static void gw_note_gpu_store_stage_slots(int stage, int slots) {
    for (int i = 0; i < slots; i++) {
        Range s = st.sbuf[stage][i];
        if (s.addr && s.size) gw_note_gpu_store_range(s.addr, s.addr + s.size);
    }
}
static void gw_note_gpu_store_stage(int stage) {
    gw_note_gpu_store_stage_slots(stage, 16);
}
static bool gw_range_cw_overridden(uint64_t a, uint64_t n) {
    for (int i = 0; i < cw_novr; i++)
        if (cw_ovr[i].base < a + n && a < cw_ovr[i].base + cw_ovr[i].size) return true;
    for (int i = 0; i < cw_npend; i++)
        if (cw_pend[i].lo < a + n && a < cw_pend[i].hi) return true;
    return false;
}
static bool gw_range_gpu_written(uint64_t a, uint64_t n) {
    for (int k = 0; k < nxsh; k++) if (xsh[k].base < a + n && a < xsh[k].base + xsh[k].size) return true;
    if (gw_gpu_wr_frame == renderer_present_count()) {
        if (gw_ngpu_wr > GW_NWR) return true;
        for (int k = 0; k < gw_ngpu_wr; k++) if (gw_gpu_wr[k].lo < a + n && a < gw_gpu_wr[k].hi) return true;
    }
    return false;
}
// the arena range [base, base + n) is read at slot from now on (drops what was published under it)
static void gw_install(uint64_t base, uint64_t n, uint64_t slot) {
    for (int i = 0; i < cw_novr;) {
        if (cw_ovr[i].base < base + n && base < cw_ovr[i].base + cw_ovr[i].size) { cw_ovr[i] = cw_ovr[--cw_novr]; continue; }
        i++;
    }
    for (int i = 0; i < cw_npend;) {
        if (cw_pend[i].lo < base + n && base < cw_pend[i].hi) { cw_pend[i] = cw_pend[--cw_npend]; continue; }
        i++;
    }
    cw_done_overwritten(base, base + n);
    xsh_retire_overlaps(base, n);
    cw_bindings_changed();
    if (cw_novr < CW_NOVR) cw_ovr[cw_novr++] = (CwOverride){base, n, slot, true, cw_frame};
}
// [XCDE] T-MORPH-HOIST: the morph / position-history chain (the sparse point writers: 32-byte records indexed by a1.w,
// read-modify-write, into a ~72 KB record buffer per batch of characters) is hoisted the same way, but in place: its
// records are read back next frame, so they stay in guest memory. That is safe when the hoisted run still sees and
// leaves what the ordinary draw would have: no GPU draw left in the main buffer wrote the buffer this frame (its
// stores would land after), and no draw recorded in this submission's main buffer read it before (it would see the
// new records). Hoisted runs that touch each other's output get a barrier inside the upload buffer (cheap: no
// attachments). XCDE_MORPH_HOIST=1 turns it on: Banquet Hall 228 -> 208 passes and 22 -> 6 barriers a frame, but the
// same fps (173.1 / 173.0 vs 173.1 / 173.1) - the morph runs were cheap once the skinning left the main buffer.
static int gw_morph_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("XCDE_MORPH_HOIST"); on = e && atoi(e) != 0; }  // (opt-in: measured neutral)
    return on;
}
typedef struct { uint64_t lo, hi, read_seq; } GwTarget;  // a record buffer and the last submission whose main buffer read it
#define GW_NTGT 16
static GwTarget gw_tgt[GW_NTGT];
static int gw_ntgt;
static uint64_t gw_tgt_lo = ~0ull, gw_tgt_hi;           // (their union, for the per-draw test)
static struct { uint64_t lo, hi; } gw_hw[64];            // written by hoisted runs since the upload buffer's last barrier
static int gw_nhw;
static uint64_t gw_hw_seq = ~0ull;
static uint64_t gw_stat_morph, gw_stat_ubar, gw_stat_war;
static void gw_note_main_reads(const Prog *pr) {  // (a draw left in the main buffer: does it read a record buffer?)
    if (!gw_ntgt) return;
    #define GW_CHK(R) do { Range r_ = (R); \
        if (r_.addr && r_.addr < gw_tgt_hi && gw_tgt_lo < r_.addr + (r_.size ? r_.size : 1)) \
            for (int t = 0; t < gw_ntgt; t++) \
                if (gw_tgt[t].lo < r_.addr + (r_.size ? r_.size : 1) && r_.addr < gw_tgt[t].hi) gw_tgt[t].read_seq = submit_seq; \
    } while (0)
    for (int i = 0; i < 16; i++) GW_CHK(st.vbuf[i]);
    const ShaderInfo *sis[3] = {pr->vi, pr->fi, pr->gi};
    for (int s = 0; s < 3; s++) {
        const ShaderInfo *si = sis[s];
        if (!si) continue;
        if (si->uses_gmem) {
            for (int i = 0; i < 16; i++) GW_CHK(st.sbuf[s][i]);
        }
        uint32_t cm = si->cbuf_mask;
        while (cm) {
            int i = __builtin_ctz(cm);
            cm &= cm - 1u;
            if (i < 18) GW_CHK(st.ubuf[s][i]);
        }
    }
    #undef GW_CHK
}
static bool gw_hw_hit(uint64_t a, uint64_t n) {
    if (gw_hw_seq != submit_seq) { gw_hw_seq = submit_seq; gw_nhw = 0; }
    if (gw_nhw > 64) return true;
    for (int i = 0; i < gw_nhw; i++) if (gw_hw[i].lo < a + n && a < gw_hw[i].hi) return true;
    return false;
}
static void gw_hw_add(uint64_t a, uint64_t n) {
    if (gw_hw_seq != submit_seq) { gw_hw_seq = submit_seq; gw_nhw = 0; }
    for (int i = 0; i < gw_nhw && gw_nhw <= 64; i++)
        if (gw_hw[i].lo <= a + n && a <= gw_hw[i].hi) {
            if (a < gw_hw[i].lo) gw_hw[i].lo = a;
            if (a + n > gw_hw[i].hi) gw_hw[i].hi = a + n;
            return;
        }
    if (gw_nhw < 64) { gw_hw[gw_nhw].lo = a; gw_hw[gw_nhw].hi = a + n; gw_nhw++; }
    else gw_nhw = 65;
}
static uint64_t gw_fb[10];
static void gw_reset(void) {
    gw_ngpu_wr = 0;
    gw_gpu_wr_frame = ~0ull;
    gw_ntgt = 0;
    gw_tgt_lo = ~0ull;
    gw_tgt_hi = 0;
    gw_nhw = 0;
    gw_hw_seq = ~0ull;
}
// [XCDE] Issue #337: a hoisted run that rewrites only part of what earlier hoisted runs left in the arena. The game
// skins a body's palette at the arena base, then e.g. a 1-bone writer rewrites matrix 0 (48 bytes) or the previous
// pose lands 48 bytes in; the face / gear readers bind the base and use the whole palette. Maxwell keeps the earlier
// run's other matrices there - a window of the new run alone sent those reads into unrelated slot memory (faces,
// boots and weapons gone, the slab across the water). Copy-on-write: a fresh slot spanning the union receives the
// earlier windows' slots (upload buffer, after their runs), then the new run (or its repeat's bytes) on top; readers
// recorded before keep the earlier slots. Returns the merged slot, 1 when nothing of the earlier windows survives
// (no merge), 0 when the union has a gap or no room (the caller falls back: the writer runs in place and
// cw_gpu_access spills the windows to the heap first).
static uint64_t gw_merge(uint64_t lo, uint64_t n, uint64_t *ulo_out, uint64_t *usz_out, uint64_t snap) {
    uint64_t ulo = lo, uhi = lo + n, covered = n;
    bool merge = false;
    *ulo_out = lo; *usz_out = n;
    for (int i = 0; i < cw_novr; i++) {
        const CwOverride *o = &cw_ovr[i];
        if (!(o->base < lo + n && lo < o->base + o->size)) continue;
        if (!o->gw) continue;  // (a CPU writer's snapshot: replaced, as before)
        uint64_t olo = o->base > lo ? o->base : lo, ohi = o->base + o->size < lo + n ? o->base + o->size : lo + n;
        covered += o->size - (ohi - olo);
        if (o->base < lo || o->base + o->size > lo + n) merge = true;
        if (o->base < ulo) ulo = o->base;
        if (o->base + o->size > uhi) uhi = o->base + o->size;
    }
    if (!merge) return 1;
    if (covered != uhi - ulo) return 0;  // (a gap between the windows: that part lives in the heap)
    uint64_t u = (cw_next + 255) & ~255ull;
    if (u + (uhi - ulo) > cw_end || cw_novr >= CW_NOVR) return 0;
    VkBufferCopy c[CW_NOVR];
    int nc = 0;
    for (int i = 0; i < cw_novr; i++) {
        const CwOverride *o = &cw_ovr[i];
        if (o->gw && o->base < lo + n && lo < o->base + o->size)
            c[nc++] = (VkBufferCopy){o->slot - HEAP_BASE, u + (o->base - ulo) - HEAP_BASE, o->size};
    }
    VkCommandBuffer up = vk_upload_cmd();  // (!gw_recording: ends the writers' rendering)
    vk_full_barrier(up);
    vkCmdCopyBuffer(up, gmem_buf, gmem_buf, (uint32_t)nc, c);
    vk_full_barrier(up);
    if (snap) {  // (a repeat: its bytes on top)
        VkBufferCopy t = {snap - HEAP_BASE, u + (lo - ulo) - HEAP_BASE, n};
        vkCmdCopyBuffer(up, gmem_buf, gmem_buf, 1, &t);
        vk_full_barrier(up);
    }
    cw_next = u + (uhi - ulo);
    cw_third_seq[cw_frame % 3] = vk_pending_seq();
    cw_sub_used = true;
    gw_stat_merge++;
    *ulo_out = ulo; *usz_out = uhi - ulo;
    return u;
}
static bool gw_draw(Prog *pr, const CmdRec *r, bool indexed, uint32_t mode) {
    bool sparse = pr->point_writer == WRITER_SPARSE;
    if (sparse ? !gw_morph_on() : pr->point_writer != WRITER_LINEAR) return false;
    if (indexed || mode != 0 || st.xfb_on || !gmem_buf || cw_verify_mode) return false;
    if (pr->fi->uses_gmem_store || pr->gi || pr->has_images) return false;
    uint32_t first = (uint32_t)r->x[1], count = (uint32_t)r->x[2], inst = r->x[4] ? (uint32_t)r->x[4] : 1;
    if (inst != 1 || !count) return false;
    // [XCDE] A linear writer with first > 0 only populates [first*48, (first+count)*48); hoisting it into a fresh
    // private slot would leave [0, first*48) uninitialized and drop any earlier override covering that prefix.
    if (!sparse && first != 0) { gw_fb[9]++; gw_stat_fallback++; return false; }
    Range s0 = st.sbuf[0][0];
    uint64_t need = sparse ? s0.size : (uint64_t)(first + count) * 48;
    if (!s0.addr || s0.addr < HEAP_BASE || !s0.size || need > s0.size || s0.addr + s0.size > HEAP_BASE + gmem_size) return false;
    bool ubar = false;  // (a barrier inside the upload buffer first: this run touches what an earlier hoisted run wrote)
    if (sparse) {
        int t = 0;
        while (t < gw_ntgt && !(gw_tgt[t].lo == s0.addr && gw_tgt[t].hi == s0.addr + s0.size)) t++;
        if (t == gw_ntgt) {
            if (gw_ntgt == GW_NTGT) { gw_fb[7]++; gw_stat_fallback++; return false; }
            gw_tgt[gw_ntgt++] = (GwTarget){s0.addr, s0.addr + s0.size, ~0ull};
            if (s0.addr < gw_tgt_lo) gw_tgt_lo = s0.addr;
            if (s0.addr + s0.size > gw_tgt_hi) gw_tgt_hi = s0.addr + s0.size;
        }
        if (gw_tgt[t].read_seq == submit_seq) { gw_stat_war++; gw_fb[8]++; gw_stat_fallback++; return false; }
        if (gw_range_gpu_written(s0.addr, s0.size) || xsh_stage_relevant(0)) { gw_fb[9]++; gw_stat_fallback++; return false; }
        for (int i = 0; i < cw_novr; i++)
            if (cw_ovr[i].base < s0.addr + s0.size && s0.addr < cw_ovr[i].base + cw_ovr[i].size) { gw_fb[9]++; gw_stat_fallback++; return false; }
        for (int i = 0; i < cw_npend; i++)
            if (cw_pend[i].lo < s0.addr + s0.size && s0.addr < cw_pend[i].hi) { gw_fb[9]++; gw_stat_fallback++; return false; }
        if (gw_hw_hit(s0.addr, s0.size)) ubar = true;
    }
    // the other storage bindings: nothing else may be written (the writer stores only through slot 0)
    for (int k = 0; k < 15; k++) {
        if (!(pr->vi->cbuf_mask & (1u << (k + 3)))) continue;
        Range u = st.ubuf[0][k];
        uint64_t usz = u.size ? u.size : 256;
        if (u.addr && (gw_range_gpu_written(u.addr, usz) || gw_range_cw_overridden(u.addr, usz))) {
            static int nlog;
            if (nlog++ < 6) {
                bool in_xsh = false;
                for (int q = 0; q < nxsh; q++) if (xsh[q].base < u.addr + usz && u.addr < xsh[q].base + xsh[q].size) in_xsh = true;
                LOG("[skin] fallback: vs %llx cb%d %llx +%llu written by %s (gpu stores this frame %d)\n", (unsigned long long)pr->code[0], k + 3,
                    (unsigned long long)u.addr, (unsigned long long)u.size, in_xsh ? "xfb shadow" : "a GPU store/snapshot", gw_ngpu_wr);
            }
            gw_fb[1]++; gw_stat_fallback++; return false; }
        if (u.addr && gw_hw_hit(u.addr, usz)) ubar = true;
    }
    VkPrimitiveTopology topo;
    uint8_t cls;
    if (!topology(mode, &topo, &cls)) return false;
    // ---- vertex streams (CPU-written: the heap in place)
    PipeKey k;
    memset(&k, 0, sizeof k);
    k.prog = pr;
    k.raster_discard = 1;
    k.samples = 1;
    k.attr_mask = pr->vi->attr_mask;
    for (uint32_t am = pr->vi->attr_mask; am; ) {
        int i = __builtin_ctz(am);
        am &= am - 1u;
        uint32_t a = i < st.nattrib ? st.attrib[i] : 0x2E;
        uint32_t fmt = a & 0xFF, stream = (a >> 8) & 0x1F, off = a >> 13;
        if (i >= st.nattrib || fmt == 0 || stream >= 16) {
            k.attr_fmt[i] = VK_FORMAT_R32G32B32A32_SFLOAT;
            k.attr_bind[i] = ZERO_BINDING;
            k.used_streams |= 1u << ZERO_BINDING;
            continue;
        }
        k.attr_fmt[i] = vertex_format_supported(vertex_format(fmt));
        k.attr_off[i] = off;
        k.attr_bind[i] = stream;
        k.used_streams |= 1u << stream;
    }
    VkBuffer vb_bufs[17];
    VkDeviceSize vb_offs[17], vb_szs[17];
    for (uint32_t sm = k.used_streams & 0xffffu; sm; ) {
        int s = __builtin_ctz(sm);
        sm &= sm - 1u;
        k.stride[s] = s < st.nstream ? st.stream[s][0] : 0;
        k.divisor[s] = s < st.nstream && k.stride[s] ? st.stream[s][1] : 0;
        if (k.divisor[s] > 1 && !g_vk.divisor) k.divisor[s] = 1;
        Range v = st.vbuf[s];
        if (!v.addr || !v.size || k.divisor[s] || gw_range_gpu_written(v.addr, v.size) || gw_range_cw_overridden(v.addr, v.size)) { gw_fb[2]++; gw_stat_fallback++; return false; }
        if (v.addr < HEAP_BASE || v.addr + v.size > HEAP_BASE + gmem_size) { gw_fb[3]++; gw_stat_fallback++; return false; }
        if (s0.addr < v.addr + v.size && v.addr < s0.addr + s0.size) { gw_fb[4]++; gw_stat_fallback++; return false; }  // (reads the arena)
        if (gw_hw_hit(v.addr, v.size)) ubar = true;
        vb_bufs[s] = gmem_buf;
        vb_offs[s] = v.addr - HEAP_BASE;
        vb_szs[s] = g_vk.robust2 ? v.size : VK_WHOLE_SIZE;
    }
    cw_new_frame();
    if (!cw_slack_ok) { gw_fb[0]++; return false; }
    // ---- T-SKIN-ONCE: the same run already recorded this frame
    CwKey key;
    memset(&key, 0, sizeof key);
    key.fp = pr->writer_hash;
    key.first = first;
    key.count = count;
    key.attr_mask = k.attr_mask;
    key.used_streams = k.used_streams;
    key.s0 = s0.addr;
    key.s0n = s0.size;
    for (int q = 0; q < 15; q++)
        if (pr->vi->cbuf_mask & (1u << (q + 3))) { key.ub[q][0] = st.ubuf[0][q].addr; key.ub[q][1] = st.ubuf[0][q].size; }
    bool key_ok = true;
    for (int i = 0, n = 0; i < 17; i++) {
        if (!(k.used_streams & (1u << i)) || i == ZERO_BINDING) continue;
        if (n >= CW_KEY_STREAMS) { key_ok = false; break; }
        key.src[n] = (const uint8_t *)(uintptr_t)st.vbuf[i].addr;
        key.src_sz[n] = st.vbuf[i].size;
        key.stride[n] = k.stride[i];
        key.fmt[n] = (uint32_t)i;
        n++;
    }
    for (int i = 0; i < 32; i++) if (k.attr_mask & (1u << i)) key.fmt[0] ^= (k.attr_fmt[i] * 131u + k.attr_off[i]) << (i & 7);
    if (!sparse && key_ok && cw_dedupe_on())
        for (int i = 0; i < cw_ndone; i++)
            if (cw_done[i].snap && !cw_done[i].dead && !memcmp(&cw_done[i].k, &key, sizeof key)) {
                uint64_t snap = (uint64_t)(uintptr_t)cw_done[i].snap, wlo, wsz;
                uint64_t u = gw_merge(s0.addr, need, &wlo, &wsz, snap);  // (#337)
                if (!u) { gw_fb[5]++; gw_stat_fallback++; return false; }
                gw_install(wlo, wsz, u == 1 ? snap : u);
                cw_third_seq[cw_frame % 3] = vk_pending_seq();
                cw_sub_used = true;
                gw_stat_dedup++;
                cw_since_barrier = true;
                return true;
            }
    // ---- a slot
    uint64_t slot = sparse ? s0.addr : (cw_next + 255) & ~255ull;
    if (!sparse && (slot + need > cw_end || cw_novr >= CW_NOVR)) { gw_fb[5]++; gw_stat_fallback++; return false; }
    // ---- pipeline (attachment-less, rasterizer discard)
    k.topo_class = cls;
    k.poly_fill = st.poly[2] != 1;
    pipe_key_canon(&k);
    uint64_t ph = hash_words(0xcbf29ce484222325ull, &k, sizeof k);
    if (!ph) ph = 1;
    HEnt *pslot = htab_slot(&pipe_tab, ph);
    Pipe *pp = pslot->val;
    if (!pp) {
        pp = calloc(1, sizeof *pp);
        pp->k = k;
        pp->t_new = SDL_GetTicksNS();
        if (!pslot->key) pipe_tab.n++;
        pslot->key = ph;
        pslot->val = pp;
        atomic_fetch_add(&pp->jobs, 1);
        run_job_urgent(build_pipeline, pp);
    } else if (atomic_load(&pp->state) == 3) {
        pp->how &= 0x80;
        atomic_store(&pp->state, 0);
        atomic_fetch_add(&pp->jobs, 1);
        run_job_urgent(build_pipeline, pp);
    }
    pp->last_used = renderer_present_count();
    if (!wait_ready(&pp->state, pp) || atomic_load(&pp->state) != 1) { gw_fb[6]++; gw_stat_fallback++; return false; }
    uint64_t win_lo = s0.addr, win_sz = need, win_slot = slot;
    if (!sparse) {  // (#337: copy-on-write over what earlier hoisted runs left there)
        uint64_t u = gw_merge(s0.addr, need, &win_lo, &win_sz, 0);
        if (!u) { gw_fb[5]++; gw_stat_fallback++; return false; }
        if (u != 1) { win_slot = u; slot = u + (s0.addr - win_lo); }
    }
    // ---- record into the upload buffer
    Sub *sb = sub();
    gw_recording = true;
    VkCommandBuffer cb = vk_upload_cmd();
    if (!sb->skin_dyn) {
        dyn_defaults(cb);
        VkViewport vp = {0, 0, 16, 16, 0, 1};
        vkCmdSetViewport(cb, 0, 1, &vp);
        if (g_vk.eds3) vkCmdSetPolygonModeEXT(cb, VK_POLYGON_MODE_FILL);
        sb->skin_dyn = true;
    }
    if (ubar) {
        if (sb->skin_open) { vkCmdEndRendering(cb); sb->skin_open = false; }
        VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
                               .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                               .dstStageMask = VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
                               .dstAccessMask = VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_2_UNIFORM_READ_BIT |
                                                VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT};
        VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
        vkCmdPipelineBarrier2(cb, &di);
        gw_nhw = 0;
        gw_stat_ubar++;
    }
    if (!sb->skin_open) {
        VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {16, 16}}, .layerCount = 1};
        vkCmdBeginRendering(cb, &ri);
        VkRect2D z = {{0, 0}, {0, 0}};
        vkCmdSetScissor(cb, 0, 1, &z);
        sb->skin_open = true;
    }
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pp->pipe);
    vkCmdSetPrimitiveTopology(cb, topo);
    // descriptor sets: slot 0 names the private slot; the main buffer's state cache is left as it was
    typeof(ss) ss_saved = ss;
    bool hr_saved = g_hr.on, hrv_saved = g_hr.vs_hit;
    g_hr.on = g_hr.vs_hit = false;
    ss.push_known = 0;
    ss.descriptor_known = 0;
    st.sbuf[0][0] = (Range){slot, need};
    float rs0[4] = {1, 1, 0, 0}, tint[8] = {0};
    VkDescriptorSet sets[2];
    sets[0] = stage_set_ex(pr, pr->set_layout[0], 0, 0, pr->vi, NULL, NULL, 0, 0, 0, NULL,
                           pr->push_set == 0 ? cb : VK_NULL_HANDLE, VK_PIPELINE_BIND_POINT_GRAPHICS);
    sets[1] = stage_set_ex(pr, pr->set_layout[1], 1, 1, pr->fi, rs0, tint, 0, 0, 0, NULL,
                           pr->push_set == 1 ? cb : VK_NULL_HANDLE, VK_PIPELINE_BIND_POINT_GRAPHICS);
    st.sbuf[0][0] = s0;
    if (pr->push_set == 1) vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->layout, 0, 1, &sets[0], 0, NULL);
    else if (pr->push_set == 0) vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->layout, 1, 1, &sets[1], 0, NULL);
    else vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->layout, 0, 2, sets, 0, NULL);
    ss = ss_saved;
    g_hr.on = hr_saved;
    g_hr.vs_hit = hrv_saved;
    for (uint32_t sm = k.used_streams & 0x1ffffu; sm; ) {
        int s = __builtin_ctz(sm);
        sm &= sm - 1u;
        if (s == ZERO_BINDING) {
            static const float zero[4] = {0, 0, 0, 1};
            VkSpan sp = vk_transient_copy(zero, 16, 16);
            vb_bufs[s] = sp.buf;
            vb_offs[s] = sp.off;
            vb_szs[s] = g_vk.robust2 ? 16 : VK_WHOLE_SIZE;
        }
        vkCmdBindVertexBuffers2(cb, (uint32_t)s, 1, &vb_bufs[s], &vb_offs[s], &vb_szs[s], NULL);
    }
    vkCmdDraw(cb, count, 1, first, 0);
    gw_recording = false;
    cw_since_barrier = true;
    if (sparse) {
        vc_mark_gpu(s0.addr - HEAP_BASE, s0.addr - HEAP_BASE + s0.size);
        gw_hw_add(s0.addr, s0.size);
        cw_done_overwritten(s0.addr, s0.addr + s0.size);
        gw_stat_morph++;
        return true;
    }
    gw_hw_add(slot, need);
    if (slot + need > cw_next) cw_next = slot + need;
    cw_third_seq[cw_frame % 3] = vk_pending_seq();
    cw_sub_used = true;
    gw_install(win_lo, win_sz, win_slot);
    if (key_ok && cw_dedupe_on()) {
        if (cw_ndone == CW_NDONE) cw_ndone = 0;
        cw_done[cw_ndone++] = (CwDone){key, s0.addr, s0.addr + need, (const uint8_t *)(uintptr_t)slot, false};
    }
    cw_since_barrier = true;
    gw_stat_draws++;
    gw_stat_points += count;
    if ((gw_stat_draws & 16383) == 0) {
        static uint64_t f0, d0, p0, q0, b0, m0, u0, w0, sp0, mg0;
        uint64_t f = renderer_present_count();
        if (f0 && f > f0)
            LOG("[skin] per frame: %.1f writer draws hoisted (%.0f points), %.1f repeats served, %.2f fell back; morph: %.1f hoisted, "
                "%.2f upload barriers, %.2f kept (read earlier in the submission), %.2f spilled, %.2f merged\n",
                (double)(gw_stat_draws - d0) / (f - f0), (double)(gw_stat_points - p0) / (f - f0),
                (double)(gw_stat_dedup - q0) / (f - f0), (double)(gw_stat_fallback - b0) / (f - f0),
                (double)(gw_stat_morph - m0) / (f - f0), (double)(gw_stat_ubar - u0) / (f - f0), (double)(gw_stat_war - w0) / (f - f0),
                (double)(gw_stat_spill - sp0) / (f - f0), (double)(gw_stat_merge - mg0) / (f - f0));
        m0 = gw_stat_morph; u0 = gw_stat_ubar; w0 = gw_stat_war; sp0 = gw_stat_spill; mg0 = gw_stat_merge;
        LOG("[skin] fallbacks by reason: %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu\n", (unsigned long long)gw_fb[0], (unsigned long long)gw_fb[1], (unsigned long long)gw_fb[2], (unsigned long long)gw_fb[3], (unsigned long long)gw_fb[4], (unsigned long long)gw_fb[5], (unsigned long long)gw_fb[6], (unsigned long long)gw_fb[7], (unsigned long long)gw_fb[8], (unsigned long long)gw_fb[9]);
        f0 = f; d0 = gw_stat_draws; p0 = gw_stat_points; q0 = gw_stat_dedup; b0 = gw_stat_fallback;
    }
    return true;
}

static void draw(CmdRec *r, bool indexed) {
    PROF_T0();
    NvnTexture *thumb = NULL;
    if (__builtin_expect(st.rt.ncolor == 1 && !st.rt.depth && st.rt.color[0] &&
                         st.rt.color[0]->width == 320 && st.rt.color[0]->height == 180 &&
                         st.rt.color[0]->format == 0x25 && st.program != NULL, 0)) {
        slot_thumb_fix();
        thumb = thumbnail_target();
    }
    draw_(r, indexed, thumb != NULL);
    if (__builtin_expect(thumb != NULL, 0)) writeback_texture(thumb);
    PROF_ADD(prof_draw);
}
static uint64_t prof_tp_;
static VkCliffBatch cliff_batch_try(CmdRec *r, Prog *pr);
// [XCDE] GitHub #121: HUD scale (runtime/ui_scale.h). XCDE_UI_SCALE=<0.5..1> overrides the setting.
static uint64_t ui_scale_menu_feedback_frame = ~0ull;
static uint64_t ui_scale_menu_frame = ~0ull;  // Last frame a menu sizing boundary was drawn.
static float ui_scale_factor(void) {
    if (menu_hud_preview_active()) return menu_hud_preview_scale() / 100.0f;
    static float env = -2;
    if (env == -2) { const char *e = getenv("XCDE_UI_SCALE"); env = e && *e ? (float)atof(e) : -1; }
    if (env > 0) return env < UI_SCALE_MIN / 100.0f ? UI_SCALE_MIN / 100.0f : env > 1.0f ? 1.0f : env;
    return ui_scale_percent(g_settings.ui_scale) / 100.0f;
}
// [XCDE] GitHub #243: screen-space bounding box (guest pixels) of a single-instance 2D UI quad from vertex cbuf 3
// and attribute 0 float positions (RG32F/RGB32F/RGBA32F). false when the draw is not a 2D cbuf-3 quad.
static bool ui_quad_box(const __typeof__(st) *state, const CmdRec *r, bool indexed, float box[4]) {
    if (!state->ubuf[0][0].addr || state->ubuf[0][0].size < 32 || !state->rt.color[0]) return false;
    const float *m = (const float *)(uintptr_t)state->ubuf[0][0].addr;
    uint32_t count = (uint32_t)r->x[2], inst = (uint32_t)(indexed ? r->x[6] : r->x[4]);
    uint8_t afmt = state->nattrib > 0 ? (uint8_t)(state->attrib[0] & 0xFF) : 0;
    if (inst > 1 || !count || count > 64 || (afmt != 0x16 && afmt != 0x22 && afmt != 0x2e)) return false;
    uint32_t a = state->attrib[0], stream = (a >> 8) & 0x1F, off = a >> 13;
    uint32_t stride = stream < (uint32_t)state->nstream ? state->stream[stream][0] : 0;
    uint64_t vb = stream < 16 ? state->vbuf[stream].addr : 0, vsz = stream < 16 ? state->vbuf[stream].size : 0;
    float lx0 = 0, ly0 = 0, lx1 = 0, ly1 = 0;
    bool any = false;
    for (uint32_t i = 0; vb && stride && i < count; i++) {
        int64_t v;
        if (indexed) {
            uint32_t it = (uint32_t)r->x[1];
            const void *ip = (const void *)(uintptr_t)r->x[3];
            if (!ip) break;
            v = it == 1 ? ((const uint16_t *)ip)[i] : it == 2 ? ((const uint32_t *)ip)[i] : ((const uint8_t *)ip)[i];
            v += (int32_t)r->x[4];
        } else v = (int64_t)r->x[1] + i;
        if (v < 0 || (uint64_t)v * stride + off + 8 > vsz) continue;
        const float *p = (const float *)(uintptr_t)(vb + (uint64_t)v * stride + off);
        if (!isfinite(p[0]) || !isfinite(p[1])) continue;
        if (!any) { lx0 = lx1 = p[0]; ly0 = ly1 = p[1]; any = true; }
        else { lx0 = fminf(lx0, p[0]); lx1 = fmaxf(lx1, p[0]); ly0 = fminf(ly0, p[1]); ly1 = fmaxf(ly1, p[1]); }
    }
    if (!any) return false;
    if (state->program && state->program->stages[0].code_hash == 0x667acba11fccef3full) {
        const float xy[8] = {m[0], m[1], 0, m[3], m[4], m[5], 0, m[7]};
        return ui_scale_box(xy, lx0, ly0, lx1, ly1, state->viewport[0], box);
    }
    return ui_scale_box(m, lx0, ly0, lx1, ly1, state->viewport[0], box);
}
static bool ui_draw_quad_box(CmdRec *r, bool indexed, float box[4]) {
    return ui_quad_box(&st, r, indexed, box);
}

// Read the tail's draw state before recording the first speech tile. No guest
// writes or Vulkan commands are performed by this bounded lookahead.
static bool ui_probe_anchor(const CmdRec *first, const ShaderInfo *fi, float *x, float *y, float *digit_bounds) {
    if (fi->ntex != 1 || fi->tex[0].is_image) return false;
    const int slot = ((int)fi->tex[0].handle_offset - 0x20) / 8;
    if (slot < 0 || slot >= 32) return false;
    __typeof__(st) probe = st;
    const uint64_t bound_texture = probe.tex[1][slot];
    const NvnDescPool *bound_pool = probe.tpool;
    float prev_x = digit_bounds ? 0.5f * (digit_bounds[0] + digit_bounds[2]) : 0;
    float direction = 0;
    const CmdRec *r = (const CmdRec *)((const uint8_t *)first + first->size);
    for (unsigned commands = 0, draws = 0; commands < 160 && draws < (digit_bounds ? 7u : 16u); ++commands) {
        switch (r->op) {
        case CMD_END: case CMD_CALL: case CMD_SET_RENDER_TARGETS:
        case CMD_UPDATE_UNIFORM_BUFFER: case CMD_DISPATCH:
        case CMD_COPY_BUFFER_TO_BUFFER:
            return digit_bounds != NULL;
        case CMD_JUMP:
            r = (const CmdRec *)(uintptr_t)r->x[0];
            continue;
        case CMD_BIND_PROGRAM:
            probe.program = (NvnProgram *)(uintptr_t)r->x[0];
            break;
        case CMD_BIND_VERTEX_ATTRIB:
            probe.nattrib = r->x[0] < 32 ? (int)r->x[0] : 32;
            if (probe.nattrib) memcpy(probe.attrib, r->extra, probe.nattrib * sizeof probe.attrib[0]);
            break;
        case CMD_BIND_VERTEX_STREAM:
            probe.nstream = r->x[0] < 16 ? (int)r->x[0] : 16;
            if (probe.nstream) memcpy(probe.stream, r->extra, probe.nstream * sizeof probe.stream[0]);
            break;
        case CMD_BIND_VERTEX_BUFFERS:
            if (r->x[0] < 16) {
                size_t n = r->x[1] < 16 - r->x[0] ? r->x[1] : 16 - r->x[0];
                memcpy(probe.vbuf + r->x[0], r->extra, n * sizeof probe.vbuf[0]);
            }
            break;
        case CMD_BIND_UNIFORM_BUFFERS:
            if (r->x[0] == 0 && r->x[1] == 0 && r->x[2])
                memcpy(&probe.ubuf[0][0], r->extra, sizeof probe.ubuf[0][0]);
            break;
        case CMD_BIND_TEXTURES:
            if (r->x[0] == 1 && r->x[1] <= (uint64_t)slot && (uint64_t)slot - r->x[1] < r->x[2])
                memcpy(&probe.tex[1][slot], (const uint8_t *)r->extra + ((uint64_t)slot - r->x[1]) * 8, 8);
            break;
        case CMD_SET_TEXTURE_POOL:
            probe.tpool = (NvnDescPool *)(uintptr_t)r->x[0];
            break;
        case CMD_SET_VIEWPORTS:
            if (r->x[0] == 0 && r->x[1]) memcpy(probe.viewport[0], r->extra, sizeof probe.viewport[0]);
            break;
        case CMD_DRAW_ELEMENTS: case CMD_DRAW_ARRAYS: {
            ++draws;
            if (!probe.program) return digit_bounds != NULL;
            uint64_t vs = probe.program->stages[0].code_hash;
            uint64_t fs = probe.program->stages[1].code_hash;
            if (digit_bounds) {
                if (vs != 0x8035ea9b9af67e59ull || fs != 0xb46dac89bce794eaull ||
                    r->op != CMD_DRAW_ELEMENTS || r->x[2] != 4 || r->x[6] != 1 ||
                    probe.tpool != bound_pool ||
                    (probe.tex[1][slot] & 0xFFFFF) != (bound_texture & 0xFFFFF))
                    return true;
                float box[4];
                if (!ui_quad_box(&probe, r, true, box)) return true;
                float next_x = 0.5f * (box[0] + box[2]), dx = next_x - prev_x;
                if (fabsf(dx) < 1 || fabsf(dx) > 48 || (direction && dx * direction < 0) ||
                    fabsf(0.5f * (box[1] + box[3]) - *y) > 6)
                    return true;
                direction = dx;
                prev_x = next_x;
                digit_bounds[0] = fminf(digit_bounds[0], box[0]);
                digit_bounds[2] = fmaxf(digit_bounds[2], box[2]);
                *x = 0.5f * (digit_bounds[0] + digit_bounds[2]);
                break;
            }
            if (vs == 0xf39db69c7fec4b72ull && fs == 0xe3e86ad310e794eaull) break;
            // The shop badge can be emitted between the panel and its tail.
            if (vs == 0x8035ea9b9af67e59ull && fs == 0xb46dac89bce794eaull && r->x[2] == 4)
                break;
            if (vs != 0x667acba11fccef3full || fs != 0x2f27feadc02db328ull || r->x[2] != 6)
                return digit_bounds != NULL;
            uint64_t handle = probe.tex[1][slot];
            uint32_t index = handle & 0xFFFFF;
            if (!handle || !probe.tpool || index >= (uint32_t)probe.tpool->count) return digit_bounds != NULL;
            const NvnTexture *texture = ((NvnTexEntry *)probe.tpool->entries)[index].tex;
            if (!texture || texture->width != 40 || texture->height != 56) return digit_bounds != NULL;
            float bounds[4];
            if (!ui_quad_box(&probe, r, r->op == CMD_DRAW_ELEMENTS, bounds)) return digit_bounds != NULL;
            *x = bounds[2];
            *y = bounds[3];
            return true;
        }
        default: break;
        }
        r = (const CmdRec *)((const uint8_t *)r + r->size);
    }
    return digit_bounds != NULL;
}

// The triangle is drawn before its label. Read the label's current layout
// origin so the triangle can bob without moving its label's scaling pivot.
static float npc_marker_anchor_y(const CmdRec *first, float x, float y, float fw, float fh) {
    NvnProgram *program = st.program;
    Range constants = st.ubuf[0][0];
    const CmdRec *r = (const CmdRec *)((const uint8_t *)first + first->size);
    for (unsigned i = 0; i < 64; ++i) {
        switch (r->op) {
        case CMD_END: case CMD_CALL: case CMD_SET_RENDER_TARGETS:
        case CMD_UPDATE_UNIFORM_BUFFER: case CMD_DISPATCH: case CMD_SET_VIEWPORTS:
        case CMD_COPY_BUFFER_TO_BUFFER:
            return y;
        case CMD_JUMP:
            r = (const CmdRec *)(uintptr_t)r->x[0];
            continue;
        case CMD_BIND_PROGRAM:
            program = (NvnProgram *)(uintptr_t)r->x[0];
            break;
        case CMD_BIND_UNIFORM_BUFFERS:
            if (r->x[0] == 0 && r->x[1] == 0 && r->x[2])
                memcpy(&constants, r->extra, sizeof constants);
            break;
        case CMD_DRAW_ELEMENTS: case CMD_DRAW_ARRAYS: {
            if (!program || r->op != CMD_DRAW_ELEMENTS || r->x[2] != 4 ||
                !constants.addr || constants.size < 32)
                return y;
            uint64_t fs = program->stages[1].code_hash;
            if (fs != 0xa273bfef2c460957ull && fs != 0x01d12398c94b9eefull &&
                fs != 0x8cb487e7c14cf9bbull)
                return y;
            const float *m = (const float *)(uintptr_t)constants.addr;
            float label_x = 0.5f * fw * (m[3] + 1.0f);
            float label_y = 0.5f * fh * (1.0f - m[7]);
            return fabsf(label_x - x) <= 0.22f * fw && fabsf(label_y - y) <= 58 ? label_y : y;
        }
        default: break;
        }
        r = (const CmdRec *)((const uint8_t *)r + r->size);
    }
    return y;
}

// The fullscreen backdrop quad uses a shared opacity on all four vertices.
static bool menu_blur_vertex_opacity(const CmdRec *draw, float *opacity) {
    Range constants = st.ubuf[0][0];
    if (!constants.addr || constants.size < 80 || st.nattrib < 2 || !draw->x[3])
        return false;
    uint32_t attr = st.attrib[1];
    uint32_t stream = (attr >> 8) & 0x1f;
    uint32_t offset = attr >> 13;
    if (stream >= 16 || stream >= (uint32_t)st.nstream || !st.vbuf[stream].addr)
        return false;
    uint32_t stride = st.stream[stream][0];
    VkFormat format = vertex_format(attr & 0xff);
    const void *indices = (const void *)(uintptr_t)draw->x[3];
    float first = 0.0f;
    for (unsigned i = 0; i < 4; ++i) {
        uint32_t index = draw->x[1] == 1 ? ((const uint16_t *)indices)[i] :
                         draw->x[1] == 2 ? ((const uint32_t *)indices)[i] :
                                          ((const uint8_t *)indices)[i];
        int64_t vertex = (int64_t)index + (int32_t)draw->x[4];
        if (vertex < 0 || !stride) return false;
        uint64_t start = (uint64_t)vertex * stride + offset;
        const uint8_t *color = (const uint8_t *)(uintptr_t)st.vbuf[stream].addr;
        float alpha;
        if ((format == VK_FORMAT_R8G8B8A8_UNORM || format == VK_FORMAT_B8G8R8A8_UNORM) &&
            start + 4 <= st.vbuf[stream].size) {
            alpha = color[start + 3] / 255.0f;
        } else if (format == VK_FORMAT_R32G32B32A32_SFLOAT && start + 16 <= st.vbuf[stream].size) {
            memcpy(&alpha, color + start + 12, sizeof alpha);
        } else {
            return false;
        }
        if (!isfinite(alpha) || (i && alpha != first)) return false;
        first = alpha;
    }
    float tint;
    memcpy(&tint, (const void *)(uintptr_t)(constants.addr + 76), sizeof tint);
    if (!isfinite(tint)) return false;
    *opacity = first * tint;
    return isfinite(*opacity);
}

// The current UI draw's anchor (guest pixels) from its element box: the clip-space transform at the start of vertex
// cbuf 3 applied to the vertex positions (attribute 0, two floats) of a small single-instance draw, or to its
// origin alone (instanced text: the string's start). false: not a 2D UI element, or it covers the frame.
static bool world_hp_fill(CmdRec *r, bool indexed, unsigned w0, unsigned h0,
                          unsigned w1, unsigned h1) {
    return indexed && r->x[0] == 7 && r->x[2] == 4 && r->x[6] == 1 &&
           w0 == 40 && h0 == 8 && w1 == 40 && h1 == 8 &&
           st.viewport[0][2] == 40 && st.viewport[0][3] == 8;
}

static bool ui_scale_element(CmdRec *r, bool indexed, ShaderInfo *fi, float *ax, float *ay, HudScaleGroup *group, float hit_box[4]) {
    static uint64_t hud_draw_serial;
    uint64_t serial = ++hud_draw_serial;
    int ntex = fi->ntex;
    if (!st.rt.color[0]) return false;
    float fw = (float)st.rt.color[0]->width, fh = (float)st.rt.color[0]->height;
    uint64_t frame = renderer_present_count();
    static UiScaleFrame uf;  // (~60 KB)
    static uint64_t uf_frame = ~0ull;
    if (uf_frame != frame) { uf_frame = frame; ui_scale_frame_begin(&uf, fw, fh); }
    uint64_t vs = st.program->stages[0].code_hash, fs = st.program->stages[1].code_hash;
    // Route dots use the minimap viewport, with many small quads in one draw.
    if (vs == 0x1683e251045be13eull && fs == 0x8b0e20708e135fe4ull && ntex == 2 &&
        tex_wh[1][0][0] == 16 && tex_wh[1][0][1] == 16 &&
        tex_wh[1][1][0] == 144 && tex_wh[1][1][1] == 144) {
        *ax = fw;
        *ay = 0;
        *group = HUD_SCALE_MAP;
        return true;
    }
    // The projected enemy HP fill uses a small masked viewport; keep it over its actor.
    const float *vp = st.viewport[0];
    if (vs == 0x81502cc47d5be13eull && fs == 0x22d2d0ca8e135fe4ull && ntex == 2 &&
        world_hp_fill(r, indexed, tex_wh[1][0][0], tex_wh[1][0][1],
                      tex_wh[1][1][0], tex_wh[1][1][1])) {
        *ax = vp[0] + 20;
        *ay = vp[1] + 4;
        *group = HUD_SCALE_WORLD_HP;
        if (hit_box) {
            hit_box[0] = vp[0];
            hit_box[1] = vp[1];
            hit_box[2] = vp[0] + vp[2];
            hit_box[3] = vp[1] + vp[3];
        }
        return true;
    }
    static uint64_t warning_frame = UINT64_MAX;
    // The animated stripes occupy their own viewport. The same shader also
    // draws the minimap, whose viewport does not match the Warning panels.
    if (vs == 0x81502cc47d5be13eull && fs == 0x22d2d0ca8e135fe4ull &&
        ui_scale_warning_viewport_anchor(st.viewport[0], fw, fh, ax, ay)) {
        warning_frame = frame;
        *group = HUD_SCALE_WARNING;
        return true;
    }
    uint32_t count = (uint32_t)r->x[2], inst = (uint32_t)(indexed ? r->x[6] : r->x[4]);
    static uint64_t achievement_frame = UINT64_MAX;
    static float achievement_plate[4];
    // Match the plate before the portrait draws, which have their own viewports.
    static uint64_t affinity_portrait_frame = UINT64_MAX;
    static float affinity_portrait_center[2];
    if (vs == 0x4fc8fb32ce0e7f7eull && fs == 0xe306e8d82c797fe4ull &&
        indexed && r->x[0] == 7 && ntex == 2 && inst == 1 && count == 4 &&
        tex_wh[1][0][0] == 576 && tex_wh[1][0][1] == 192 &&
        tex_wh[1][1][0] == 32 && tex_wh[1][1][1] == 32 &&
        st.viewport[0][2] == 32 && st.viewport[0][3] == 32) {
        affinity_portrait_frame = frame;
        affinity_portrait_center[0] = vp[0] + 16;
        affinity_portrait_center[1] = vp[1] + 16;
        float portrait_box[4] = {vp[0], vp[1], vp[0] + 32, vp[1] + 32};
        if (hit_box) memcpy(hit_box, portrait_box, sizeof portrait_box);
        bool in_notice = achievement_frame == frame && ui_scale_in_plate(portrait_box, achievement_plate);
        *ax = fw;
        *ay = in_notice ? 0.5f * fh : fh;
        *group = in_notice ? HUD_SCALE_ACHIEVEMENT : HUD_SCALE_AFFINITY;
        return true;
    }
    if (!st.ubuf[0][0].addr || st.ubuf[0][0].size < 32) return false;
    const float *m = (const float *)(uintptr_t)st.ubuf[0][0].addr;
    float lx0 = 0, ly0 = 0, lx1 = 0, ly1 = 0;
    if (indexed && r->x[0] == 4 && count == 384 && inst == 1 && ntex == 1 &&
        vs == 0x667acba11fccef3full && fs == 0xb46dac89bce794eaull &&
        tex_wh[1][0][0] == 32 && tex_wh[1][0][1] == 32 &&
        (st.color_state[0] & 1) && st.blend[0][1] == 5 && st.blend[0][2] == 6) {
        *ax = 0.5f * fw;
        *ay = 0.5f * fh;
        *group = HUD_SCALE_TIMING;
        return true;
    }
    bool layout_text = vs == 0x1ab787fcb8842a77ull || vs == 0xebabf577426310baull ||
                       vs == 0x6e9cb8abbdb6526aull;
    bool glyph_text = inst >= 1 && inst <= 4096 && st.nattrib > 2 && (st.attrib[2] & 0xFF) == 0x2e;
    if (glyph_text) {
        uint32_t stream = (st.attrib[2] >> 8) & 0x1F;
        glyph_text = stream < (uint32_t)st.nstream && st.stream[stream][1] == 1;
    }
    if (glyph_text) {
        // a text string: one instance per glyph, attribute 2 = its rectangle (width, height, x, y) in the string's
        // space (the glyph quad is x + a0.x * width, y + a0.y * height)
        uint32_t a = st.attrib[2], stream = (a >> 8) & 0x1F, off = a >> 13;
        uint32_t stride = stream < (uint32_t)st.nstream ? st.stream[stream][0] : 0;
        uint64_t vb = stream < 16 ? st.vbuf[stream].addr : 0, vsz = stream < 16 ? st.vbuf[stream].size : 0;
        uint64_t base = (uint64_t)(indexed ? r->x[5] : r->x[3]);
        float gx[2] = {0, 1}, gy[2] = {0, 1};
        if (layout_text) {
            if (st.ubuf[0][0].size < 28 * sizeof(float)) return false;
            ui_scale_glyph_quad(m + 20, gx, gy);
        }
        bool any = false;
        for (uint32_t i = 0; vb && stride && i < inst; i++) {
            uint64_t at = (base + i) * stride + off;
            if (at + 16 > vsz) break;
            const float *p = (const float *)(uintptr_t)(vb + at);
            bool sane = true;
            for (int k = 0; k < 4; k++) sane &= isfinite(p[k]) && fabsf(p[k]) < 1e4f;
            if (!sane) continue;
            float x0 = fmaf(gx[0], p[0], p[2]), x1 = fmaf(gx[1], p[0], p[2]);
            float y0 = fmaf(gy[0], p[1], p[3]), y1 = fmaf(gy[1], p[1], p[3]);
            if (!isfinite(x0) || !isfinite(x1) || !isfinite(y0) || !isfinite(y1)) continue;
            if (x0 > x1) { float t = x0; x0 = x1; x1 = t; }
            if (y0 > y1) { float t = y0; y0 = y1; y1 = t; }
            if (!any) { lx0 = x0; lx1 = x1; ly0 = y0; ly1 = y1; any = true; }
            else { lx0 = fminf(lx0, x0); lx1 = fmaxf(lx1, x1); ly0 = fminf(ly0, y0); ly1 = fmaxf(ly1, y1); }
        }
        if (!any) return false;
    }
    float box[4];
    // These text shaders use cb3[0].z for depth and evaluate clip XY at z = 0.
    const float text_m[8] = {m[0], m[1], 0, m[3], m[4], m[5], 0, m[7]};
    bool have_box = glyph_text
        ? ui_scale_box(layout_text ? text_m : m, lx0, ly0, lx1, ly1, st.viewport[0], box)
        : ui_draw_quad_box(r, indexed, box) ||
          ui_scale_box(m, 0, 0, 0, 0, st.viewport[0], box);
    if (hit_box && have_box) memcpy(hit_box, box, sizeof box);
    bool sprite = vs == 0x667acba11fccef3full && fs == 0x2f27feadc02db328ull && ntex == 1;
    // Match the enemy banner's backdrop and its foreground layers before
    // the generic classifier can associate them with moving world markers.
    static uint64_t enemy_plate_frame = UINT64_MAX;
    static float enemy_plate[4];
    const unsigned sprite_w = tex_wh[1][0][0], sprite_h = tex_wh[1][0][1];
    // The loot window is a nine-slice panel around the centre of the field HUD.
    static uint64_t items_frame = UINT64_MAX;
    bool items_bounds = have_box && box[0] >= 0.34f * fw && box[2] <= 0.66f * fw &&
                        box[1] >= 0.23f * fh && box[3] <= 0.64f * fh;
    bool window_tile = vs == 0xf39db69c7fec4b72ull && fs == 0xe3e86ad310e794eaull &&
                       ntex == 1 && count == 6 && inst == 1;
    NvnTexture *items_tile = items_bounds && window_tile && sprite_w == 16 && sprite_h == 16
        ? shader_texture_object(1, &fi->tex[0]) : NULL;
    if (items_tile && (items_tile->format == 0x44 || items_tile->format == 0x42))
        items_frame = frame;
    if (items_bounds && items_frame == frame &&
        (window_tile || (glyph_text && vs == 0xebabf577426310baull) ||
         (vs == 0xa685500922f4ead7ull && fs == 0xa7e0523761a10e91ull) ||
         (sprite && sprite_w == 384 && sprite_h == 32) ||
         (vs == 0x8035ea9b9af67e59ull && fs == 0xb46dac89bce794eaull &&
          ((sprite_w == 280 && sprite_h == 80) || (sprite_w == 416 && sprite_h == 320))))) {
        *ax = 0.5f * fw;
        *ay = 0.435f * fh;
        *group = HUD_SCALE_ITEMS;
        return true;
    }
    // The day/night change announcement is separate from the minimap clock.
    static uint64_t time_notice_frame = UINT64_MAX, time_notice_serial;
    bool time_notice_text = have_box && glyph_text && layout_text && sprite_w == 1852 && sprite_h == 2196 &&
        box[0] >= 0.42f * fw && box[0] <= 0.46f * fw && box[2] <= 0.62f * fw &&
        box[1] >= 0.37f * fh && box[3] <= 0.48f * fh;
    bool time_notice_sprite = have_box && sprite && inst == 1 && count == 6;
    bool time_notice_sheen = time_notice_sprite && sprite_w == 288 && sprite_h == 72 &&
        fabsf(box[0] + box[2] - fw) <= 0.16f * fw &&
        (box[1] + box[3]) >= 0.60f * fh && (box[1] + box[3]) <= 1.10f * fh;
    bool follows_time_notice = time_notice_frame == frame && serial == time_notice_serial + 1;
    bool time_notice_icon = time_notice_sprite && sprite_w == 80 && sprite_h == 80 && follows_time_notice;
    bool time_notice_sparkle = time_notice_sprite && follows_time_notice && sprite_w == sprite_h &&
        (sprite_w == 24 || sprite_w == 32) &&
        (st.color_state[0] & 1) && st.blend[0][1] == 2 && st.blend[0][2] == 2;
    if (time_notice_text || time_notice_sheen || time_notice_icon || time_notice_sparkle) {
        time_notice_frame = frame;
        time_notice_serial = serial;
        *ax = 0.5f * fw;
        *ay = (312.0f / 720.0f) * fh;
        *group = HUD_SCALE_TIME_NOTICE;
        return true;
    }
    // The discovery banner and the side notification use distinct anchors.
    static uint64_t landmark_frame = UINT64_MAX;
    bool landmark_art = sprite && indexed && count == 6 && inst == 1 &&
                        sprite_w == 656 && sprite_h == 432;
    if (landmark_art) landmark_frame = frame;
    bool landmark_text = have_box && landmark_frame == frame && layout_text && glyph_text &&
        fabsf(box[0] + box[2] - fw) <= 0.08f * fw &&
        box[1] >= 0.25f * fh && box[3] <= 0.58f * fh;
    if (landmark_art || landmark_text) {
        *ax = 0.5f * fw;
        *ay = 0.5f * fh;
        *group = HUD_SCALE_LANDMARK;
        return true;
    }
    bool achievement_backdrop = vs == 0x81502cc47d5be13eull && fs == 0x2ce1fef6d2fe4bd0ull &&
        indexed && count == 4 && inst == 1 && ntex == 3 && sprite_w == 344 && sprite_h == 88 &&
        tex_wh[1][1][0] == 8 && tex_wh[1][1][1] == 8 &&
        vp[0] >= 0.65f * fw && vp[1] >= 0.35f * fh && vp[1] <= 0.60f * fh &&
        vp[2] == 344 && vp[3] == 88;
    bool achievement_sprite = have_box && sprite && indexed && count == 6 && inst == 1 &&
        sprite_w == 344 && sprite_h == 88 && box[0] >= 0.65f * fw &&
        box[1] >= 0.35f * fh && box[1] <= 0.60f * fh;
    if (achievement_backdrop || achievement_sprite) {
        achievement_frame = frame;
        if (achievement_backdrop) {
            achievement_plate[0] = vp[0];
            achievement_plate[1] = vp[1];
            achievement_plate[2] = vp[0] + vp[2];
            achievement_plate[3] = vp[1] + vp[3];
        } else {
            memcpy(achievement_plate, box, sizeof achievement_plate);
        }
    }
    bool pickup_icon = have_box && achievement_frame == frame &&
        vs == 0x8035ea9b9af67e59ull && fs == 0xb46dac89bce794eaull &&
        ntex == 1 && count == 4 && inst == 1 && sprite_w == 416 && sprite_h == 320 &&
        ui_scale_in_plate(box, achievement_plate);
    bool affinity_hearts = have_box && achievement_frame == frame &&
        vs == 0x8035ea9b9af67e59ull && fs == 0xb46dac89bce794eaull &&
        ntex == 1 && count == 4 && inst == 1 && sprite_w == 480 && sprite_h == 64 &&
        ui_scale_in_plate(box, achievement_plate);
    bool notice_icon = have_box && achievement_frame == frame &&
        vs == 0x8035ea9b9af67e59ull && fs == 0xb46dac89bce794eaull &&
        ntex == 1 && count == 4 && inst == 1 &&
        ((sprite_w == 448 && sprite_h == 280) || (sprite_w == 512 && sprite_h == 256)) &&
        box[2] >= achievement_plate[0] - 16 && box[0] <= achievement_plate[2] + 16 &&
        box[3] >= achievement_plate[1] - 16 && box[1] <= achievement_plate[3] + 48;
    if (achievement_backdrop || achievement_sprite || pickup_icon || affinity_hearts || notice_icon ||
        (have_box && achievement_frame == frame && layout_text && glyph_text &&
         ui_scale_in_plate(box, achievement_plate))) {
        *ax = fw;
        *ay = 0.5f * fh;
        *group = HUD_SCALE_ACHIEVEMENT;
        return true;
    }
    // Both halves of the bottom HUD strip follow the Arts palette anchor.
    if (sprite && indexed && r->x[0] == 4 && count == 6 && inst == 1 &&
        sprite_w == 640 && sprite_h == 80 && (st.color_state[0] & 1) &&
        st.blend[0][1] == 2 && st.blend[0][2] == 6 && st.blend[0][5] == 1) {
        NvnTexture *strip = shader_texture_object(1, &fi->tex[0]);
        if (strip && strip->format == 0x4d) {
            *ax = 0.5f * fw;
            *ay = fh;
            *group = HUD_SCALE_ARTS;
            return true;
        }
    }
    // The timing prompt's background and button share the ring's center.
    if (have_box && sprite && indexed && r->x[0] == 4 && count == 6 && inst == 1 &&
        sprite_w == sprite_h && (sprite_w == 224 || sprite_w == 96 || sprite_w == 488) &&
        fabsf(box[0] + box[2] - fw) < 0.04f * fw &&
        fabsf(box[1] + box[3] - fh) < 0.04f * fh) {
        *ax = 0.5f * fw;
        *ay = 0.5f * fh;
        *group = HUD_SCALE_TIMING;
        return true;
    }
    if (have_box && affinity_portrait_frame == frame && sprite && indexed &&
        r->x[0] == 4 && count == 6 && inst == 1 && sprite_w == 32 && sprite_h == 32 &&
        fabsf(0.5f * (box[0] + box[2]) - affinity_portrait_center[0]) < 1.0f &&
        fabsf(0.5f * (box[1] + box[3]) - affinity_portrait_center[1]) < 1.0f &&
        box[2] - box[0] >= 24 && box[2] - box[0] <= 40 &&
        box[3] - box[1] >= 24 && box[3] - box[1] <= 40) {
        bool in_notice = achievement_frame == frame && ui_scale_in_plate(box, achievement_plate);
        *ax = fw;
        *ay = in_notice ? 0.5f * fh : fh;
        *group = in_notice ? HUD_SCALE_ACHIEVEMENT : HUD_SCALE_AFFINITY;
        return true;
    }
    bool enemy_backdrop = vs == 0x81502cc47d5be13eull && fs == 0x2ce1fef6d2fe4bd0ull &&
        ntex == 3 && count == 4 && inst == 1 && sprite_w == 544 && sprite_h == 80;
    if (have_box && sprite && inst == 1 && count == 6 &&
        sprite_w == 544 && sprite_h == 88 && box[3] <= 0.15f * fh) {
        enemy_plate_frame = frame;
        memcpy(enemy_plate, box, sizeof enemy_plate);
    }
    // The same atlas draws party effects. Only icons above the current enemy plate
    // use its top-centre anchor and their own configurator selection.
    bool status_atlas = vs == 0x8035ea9b9af67e59ull && fs == 0xb46dac89bce794eaull &&
                        ntex == 1 && count == 4 && inst == 1 && sprite_w == 448 && sprite_h == 280;
    bool rose_atlas = vs == 0x8035ea9b9af67e59ull && fs == 0xb46dac89bce794eaull &&
        ntex == 1 && count == 4 && inst == 1 && sprite_w == 224 && sprite_h == 56;
    static uint64_t rose_strip_frame = UINT64_MAX, rose_strip_serial;
    const bool above_enemy = have_box && enemy_plate_frame == frame &&
        box[0] >= enemy_plate[0] - 48 && box[2] <= enemy_plate[2] + 48 &&
        box[1] >= -32 && 0.5f * (box[1] + box[3]) <= enemy_plate[1] + 8;
    bool rose_strip = sprite && inst == 1 && count == 6 && sprite_w == 96 && sprite_h == 32;
    bool rose_follow = sprite && inst == 1 && count == 6 &&
        rose_strip_frame == frame && serial == rose_strip_serial + 1;
    const NvnTexture *rose_cap = rose_follow && sprite_w == 24 && sprite_h == 24
        ? shader_texture_object(1, &fi->tex[0]) : NULL;
    bool rose_timer_cap = rose_cap && rose_cap->format == 0x4d && rose_cap->addr == 0x7288eac000ull;
    bool rose_glow = rose_follow && sprite_w == 48 && sprite_h == 48;
    bool rose_timer = (above_enemy && rose_strip) || rose_timer_cap || rose_glow;
    if (have_box && rose_timer) {
        rose_strip_frame = frame;
        rose_strip_serial = serial;
    }
    if (have_box && ((above_enemy && rose_atlas) || rose_timer ||
        (status_atlas && box[0] >= 0.26f * fw && box[2] <= 0.75f * fw &&
        box[1] >= -0.04f * fh && 0.5f * (box[1] + box[3]) < 0.06f * fh))) {
        *ax = 0.5f * fw;
        *ay = 0;
        *group = HUD_SCALE_ENEMY_EFFECTS;
        return true;
    }
    bool enemy_contents = have_box && enemy_plate_frame == frame &&
        ui_scale_in_plate(box, enemy_plate) &&
        ((layout_text && glyph_text) || (sprite && count == 6) ||
         (vs == 0x8035ea9b9af67e59ull && fs == 0xb46dac89bce794eaull &&
          ntex == 1 && sprite_w == 160 && sprite_h == 40));
    static uint64_t enemy_attack_frame = UINT64_MAX;
    static float enemy_attack_box[4];
    bool enemy_attack = have_box && sprite && count == 6 && inst == 1 &&
        sprite_w == 568 && sprite_h == 80 && box[1] >= 0.08f * fh &&
        box[3] <= 0.27f * fh && fabsf(box[0] + box[2] - fw) < 0.02f * fw;
    if (enemy_attack) {
        enemy_attack_frame = frame;
        memcpy(enemy_attack_box, box, sizeof enemy_attack_box);
    }
    bool attack_particles = have_box && sprite && inst == 1 && count == 6 &&
        (st.color_state[0] & 1) && st.blend[0][1] == 2 && st.blend[0][2] == 2 &&
        ((sprite_w == 32 && sprite_h == 32) || (sprite_w == 408 && sprite_h == 64)) &&
        box[2] >= enemy_attack_box[0] && box[0] <= enemy_attack_box[2] &&
        box[1] >= enemy_attack_box[1] - 16 && box[3] <= enemy_attack_box[3] + 96;
    if (enemy_backdrop || enemy_contents || enemy_attack ||
        (have_box && enemy_attack_frame == frame &&
         (attack_particles || (layout_text && glyph_text && ui_scale_in_plate(box, enemy_attack_box))))) {
        *ax = 0.5f * fw;
        *ay = 0;
        *group = HUD_SCALE_ENEMY;
        return true;
    }
    // The loading logo is a stack of sprites around the animated emblem.
    // Use the large backdrop to identify the shared 80 and 144 px layers.
    static uint64_t loading_logo_frame = UINT64_MAX;
    // The opening animation draws a masked line before the illustration.
    static uint64_t area_title_frame = UINT64_MAX;
    bool title_art = sprite && inst == 1 && count == 6 && sprite_w == 1024 && sprite_h == 296;
    bool title_line = vs == 0x81502cc47d5be13eull && fs == 0x22d2d0ca8e135fe4ull && ntex == 2 &&
        inst == 1 && count == 4 && sprite_w == 1024 && sprite_h == 296 &&
        tex_wh[1][1][0] == 1280 && tex_wh[1][1][1] == 8;
    if (title_art || title_line) {
        area_title_frame = frame;
        return false;
    }
    if (area_title_frame == frame) {
        bool in_title_band = !have_box || (box[1] >= 0.20f * fh && box[3] <= 0.80f * fh);
        bool title_effect = in_title_band && sprite && inst == 1 && count == 6 &&
            ((sprite_h == 16 && (sprite_w == 24 || sprite_w == 120 || sprite_w == 176)) ||
             (sprite_w == 872 && sprite_h == 56) || (sprite_w == 584 && sprite_h == 104) ||
             (sprite_w == 40 && sprite_h == 296) || (sprite_w == 288 && sprite_h == 288) ||
             (sprite_w == 1280 && sprite_h == 240) ||
             (sprite_w == sprite_h && (sprite_w == 48 || sprite_w == 88 || sprite_w == 96)));
        bool title_text = have_box && glyph_text && layout_text && fs == 0x8cb487e7c14cf9bbull &&
                          box[1] >= 0.42f * fh && box[3] <= 0.60f * fh;
        if (title_effect || title_text) return false;
    }
    bool logo_backdrop = sprite && count == 6 && sprite_w == 584 && sprite_h == 584;
    if (logo_backdrop) loading_logo_frame = frame;
    bool logo_layer = sprite && count == 6 && loading_logo_frame == frame &&
                      sprite_w == sprite_h && (sprite_w == 80 || sprite_w == 144);
    bool emblem_texture = sprite_w == 248 && sprite_h == 504;
    bool static_emblem = sprite && count == 6 && emblem_texture;
    bool animated_emblem = vs == 0x81502cc47d5be13eull && fs == 0x22d2d0ca8e135fe4ull &&
                           count == 4 && ntex == 2 && emblem_texture &&
                           tex_wh[1][1][0] == 248 && tex_wh[1][1][1] == 504;
    // Auto-save can draw without the loading-screen backdrop.
    bool autosave_sprite = false;
    if (have_box && sprite && count == 6 && inst == 1 && sprite_w == sprite_h &&
        (sprite_w == 80 || sprite_w == 144) && box[2] <= 0.18f * fw && box[1] >= 0.75f * fh) {
        const NvnTexture *tile = shader_texture_object(1, &fi->tex[0]);
        if (tile && tile->format == 0x4d) {
            uint64_t addr = tile->addr;
            autosave_sprite = addr == 0x72868c5000ull || addr == 0x728688b000ull ||
                            addr == 0x728680e000ull || addr == 0x728687d000ull || addr == 0x72868d3000ull ||
                            addr == 0x72868d8000ull || addr == 0x72868dd000ull;
        }
    }
    if (autosave_sprite && loading_logo_frame != frame) {
        *ax = 0;
        *ay = fh;
        *group = HUD_SCALE_AUTOSAVE;
        return true;
    }
    if (logo_backdrop || logo_layer || static_emblem || animated_emblem) return false;
    static uint64_t chance_plate_frame = UINT64_MAX;
    static float chance_plate[4];
    if (have_box && sprite && inst == 1 && count == 6) {
        if (sprite_w == 32 && sprite_h == 32 && ui_scale_party_gauge_icon(box, fw, fh)) {
            *ax = 0;
            *ay = 0;
            *group = HUD_SCALE_PARTY;
            return true;
        }
        if (ui_scale_chance_texture(sprite_w, sprite_h)) {
            if (sprite_w == 400 && sprite_h == 56) {
                chance_plate_frame = frame;
                memcpy(chance_plate, box, sizeof chance_plate);
            }
            *ax = 0.5f * fw;
            *ay = fh;
            *group = HUD_SCALE_CHANCE;
            return true;
        }
    }
    // Match the label to its plate before the generic HUD grouping.
    if (have_box && glyph_text && layout_text && fs == 0x8cb487e7c14cf9bbull &&
        chance_plate_frame == frame && ui_scale_in_plate(box, chance_plate)) {
        *ax = 0.5f * fw;
        *ay = fh;
        *group = HUD_SCALE_CHANCE;
        return true;
    }
    if (have_box && sprite && tex_wh[1][0][0] == 80 && tex_wh[1][0][1] == 80 &&
        ui_scale_arts_indicator_anchor(box, fw, fh, ax, ay)) {
        *group = HUD_SCALE_ARTS;
        return true;
    }
    bool warning_glow = sprite &&
        ((tex_wh[1][0][0] == 232 && tex_wh[1][0][1] == 64) ||
         (tex_wh[1][0][0] == 200 && tex_wh[1][0][1] == 112));
    bool warning_label = warning_frame == frame && layout_text && glyph_text &&
                         fs == 0x8cb487e7c14cf9bbull;
    if (have_box && (warning_glow || warning_label) &&
        ui_scale_warning_anchor(box, fw, fh, ax, ay)) {
        *group = HUD_SCALE_WARNING;
        return true;
    }
    if (!have_box) {
        if (getenv("XCDE_UI_SCALE_LOG") && g_debug_frame)
            LOG("[ui-scale] vs %llx inst %u count %u: no 2D transform (cb3 %g %g %g %g %g %g %g %g, size %u)\n",
                (unsigned long long)st.program->stages[0].code_addr, inst, count, m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7],
                (unsigned)st.ubuf[0][0].size);
        return false;
    }
    // The active battle art icon atlas also identifies the palette while
    // the central slot changes shape during animation.
    if (vs == 0x8035ea9b9af67e59ull && ntex == 1 &&
        tex_wh[1][0][0] == 2560 && tex_wh[1][0][1] == 2080 &&
        box[1] >= 0.71f * fh && box[3] <= 1.02f * fh)
        uf.arts = true;
    bool bubble_panel = window_tile && sprite_w == 88 && (sprite_h == 56 || sprite_h == 72);
    static uint64_t bubble_frame = UINT64_MAX, bubble_serial;
    static unsigned bubble_tiles;
    static float bubble_x, bubble_y;
    bool bubble_piece = (window_tile && (sprite_w == 8 || sprite_w == 24 || sprite_w == 88)) ||
        (sprite && count == 6 && ((sprite_w == 40 && sprite_h == 56) ||
                                  (sprite_w == 24 && sprite_h == 16))) ||
        (glyph_text && vs == 0xebabf577426310baull);
    bool bubble_sequence = bubble_frame == frame && serial == bubble_serial + 1;
    bool shop_marker = vs == 0x8035ea9b9af67e59ull && fs == 0xb46dac89bce794eaull &&
        ntex == 1 && count == 4 && inst == 1 && sprite_w == 672 && sprite_h == 384;
    // A badge drawn after the complete nine-slice panel belongs to
    // the bubble. A standalone draw of the same atlas is a world marker.
    bool bubble_badge = shop_marker && bubble_sequence && bubble_tiles == 9;
    if (bubble_sequence && shop_marker) bubble_serial = serial;
    bool follows_bubble = bubble_sequence && (bubble_piece || bubble_badge);
    if (bubble_panel || follows_bubble) {
        if (!follows_bubble) {
            bubble_x = 0.5f * (box[0] + box[2]);
            bubble_y = box[3] + 56.0f;
            ui_probe_anchor(r, fi, &bubble_x, &bubble_y, NULL);
            bubble_frame = frame;
            bubble_tiles = 0;
        }
        if (window_tile && bubble_tiles < 10) ++bubble_tiles;
        if (bubble_badge) bubble_tiles = 10;
        bubble_serial = serial;
        *ax = bubble_x;
        *ay = bubble_y;
        *group = HUD_SCALE_SPEECH;
        return true;
    }
    // The minimap frame identifies the following tiles, icons and clock.
    static uint64_t minimap_frame = UINT64_MAX;
    static float minimap_left, minimap_bottom;
    if (sprite && inst == 1 && count == 6 &&
        tex_wh[1][0][0] == 176 && tex_wh[1][0][1] == 176 &&
        box[0] >= 0.80f * fw && box[1] <= 0.04f * fh && box[2] >= 0.97f * fw) {
        minimap_frame = frame;
        minimap_left = box[0];
        minimap_bottom = box[3];
    }
    // The day/night icon and location name can sit below the minimap bounds.
    static uint64_t minimap_caption_frame = UINT64_MAX;
    bool caption_bounds = box[0] >= 0.80f * fw && box[2] <= 1.02f * fw &&
                          box[1] >= 0.18f * fh && box[3] <= 0.34f * fh;
    bool caption_icon = minimap_frame == frame && caption_bounds && sprite &&
                        indexed && r->x[0] == 4 && count == 6 && inst == 1 &&
                        sprite_w == 56 && sprite_h == 56;
    if (caption_icon) minimap_caption_frame = frame;
    if (caption_icon || (minimap_caption_frame == frame && caption_bounds && layout_text && glyph_text)) {
        *ax = fw;
        *ay = 0;
        *group = HUD_SCALE_MAP;
        return true;
    }
    if (minimap_frame == frame) {
        if (box[0] >= minimap_left - 0.015f * fw && box[2] <= fw + 0.025f * fw &&
            box[1] >= -0.04f * fh && box[3] <= minimap_bottom + 0.045f * fh) {
            *ax = fw;
            *ay = 0;
            *group = HUD_SCALE_MAP;
            return true;
        }
    }
    // Vision cards can be centred above the scene or stacked at the right edge.
    static uint64_t vision_frame = UINT64_MAX;
    static float vision_anchor_x, vision_card_x;
    float vision_cx = 0.5f * (box[0] + box[2]);
    bool vision_plate = sprite && inst == 1 && count == 6 && sprite_w == 272 && sprite_h == 72 &&
        box[1] >= -0.10f * fh && box[1] <= 0.25f * fh;
    bool vision_portrait = vs == 0x4fc8fb32ce0e7f7eull && fs == 0xe306e8d82c797fe4ull &&
        ntex == 2 && tex_wh[1][1][0] == 256 && tex_wh[1][1][1] == 72 &&
        vp[2] == 256 && vp[3] == 72 && vp[1] <= 0.25f * fh;
    if (vision_plate || vision_portrait) {
        vision_frame = frame;
        vision_card_x = vision_portrait ? vp[0] + 128 : vision_cx;
        vision_anchor_x = vision_card_x >= 0.72f * fw ? fw : 0.5f * fw;
        if (vision_portrait && hit_box) {
            hit_box[0] = vp[0];
            hit_box[1] = vp[1];
            hit_box[2] = vp[0] + vp[2];
            hit_box[3] = vp[1] + vp[3];
        }
    }
    bool vision_detail = vision_frame == frame && box[1] >= -0.08f * fh && box[3] <= 0.38f * fh &&
        ((fabsf(vision_cx - vision_card_x) <= 144 && (sprite || (layout_text && glyph_text))) ||
         (sprite && sprite_w == 368 && sprite_h == 24));
    if (vision_plate || vision_portrait || vision_detail) {
        *ax = vision_anchor_x;
        *ay = 0;
        *group = HUD_SCALE_VISION;
        return true;
    }
    // The command legend is screen-fixed even while the nearby HUD animates.
    bool command_legend = box[0] >= 0.80f * fw && box[2] <= fw &&
        box[1] >= 0.30f * fh && box[3] <= 0.48f * fh &&
        ((layout_text && glyph_text) || (vs == 0x8035ea9b9af67e59ull &&
         fs == 0xb46dac89bce794eaull && ntex == 1 && sprite_w == 384 && sprite_h == 192));
    if (command_legend) {
        *ax = fw;
        *ay = 0;
        *group = HUD_SCALE_COMMANDS;
        return true;
    }
    // The Story Memo background and cards identify the panel before its controls.
    static uint64_t story_memo_frame = UINT64_MAX;
    bool memo_sprite = sprite && inst == 1 && count == 6;
    bool memo_backdrop = memo_sprite && tex_wh[1][0][0] == 536 && tex_wh[1][0][1] == 56 &&
                         box[2] >= 0.98f * fw && box[3] >= 0.99f * fh;
    bool memo_card = memo_sprite && tex_wh[1][0][0] == 616 && tex_wh[1][0][1] == 184 &&
                     ui_scale_story_memo_piece(box, fw, fh);
    if (memo_backdrop || memo_card) story_memo_frame = frame;
    // The Area bubble uses three panel slices followed by the name and label.
    static uint64_t area_bubble_frame = UINT64_MAX;
    static unsigned area_bubble_slices, area_bubble_labels;
    if (area_bubble_frame != frame) {
        area_bubble_frame = frame;
        area_bubble_slices = area_bubble_labels = 0;
    }
    bool area_bubble_panel = story_memo_frame == frame &&
        vs == 0xf39db69c7fec4b72ull && fs == 0xe3e86ad310e794eaull &&
        ntex == 1 && count == 6 && inst == 1 && sprite_h == 80 &&
        (sprite_w == 80 || sprite_w == 96);
    if (area_bubble_panel) {
        area_bubble_slices++;
        area_bubble_labels = sprite_w == 96 && area_bubble_slices == 3 ? 2 : 0;
        *ax = fw;
        *ay = fh;
        *group = HUD_SCALE_MEMO;
        return true;
    }
    if (area_bubble_labels && glyph_text && layout_text && fs == 0x8cb487e7c14cf9bbull) {
        area_bubble_labels--;
        *ax = fw;
        *ay = fh;
        *group = HUD_SCALE_MEMO;
        return true;
    }
    bool memo_arrow = memo_sprite && sprite_w == 64 && sprite_h == 64 &&
        box[0] >= 0.44f * fw && box[2] <= 1.03f * fw &&
        box[1] >= 0.69f * fh && box[3] <= 1.02f * fh;
    // The collapsed Story shortcut has no memo panel in the draw stream.
    bool story_shortcut = false;
    if (box[0] >= 0.88f * fw && box[1] >= 0.92f * fh &&
        box[2] <= 1.02f * fw && box[3] <= 1.02f * fh) {
        const NvnTexture *button = memo_sprite && sprite_w == 48 && sprite_h == 48
            ? shader_texture_object(1, &fi->tex[0]) : NULL;
        story_shortcut = (button && button->format == 0x4d && button->addr == 0x728cac9000ull) ||
            (glyph_text && layout_text && inst == 5 && sprite_w == 1852 && sprite_h == 2196 &&
             (fs == 0xa273bfef2c460957ull || fs == 0x01d12398c94b9eefull || fs == 0x8cb487e7c14cf9bbull));
    }
    if (story_shortcut ||
        (story_memo_frame == frame && (memo_backdrop || memo_arrow || ui_scale_story_memo_piece(box, fw, fh)))) {
        *ax = fw;
        *ay = fh;
        *group = HUD_SCALE_MEMO;
        return true;
    }
    bool action_panel = sprite && count == 6 && inst == 1 &&
        ((sprite_w == 224 && sprite_h == 48) || (sprite_w == 456 && sprite_h == 72));
    bool action_dot = sprite && count == 6 && inst == 1 && sprite_w == 32 && sprite_h == 32 &&
        box[2] - box[0] <= 40 && box[3] - box[1] <= 40;
    bool world_panel = ui_scale_world_panel(&uf, box, fh, bubble_panel || action_panel);
    static uint64_t item_marker_frame = UINT64_MAX, item_marker_serial;
    static uint64_t action_frame = UINT64_MAX;
    static float item_x, item_y, action_x, action_y;
    float item_cx = 0.5f * (box[0] + box[2]);
    float item_cy = 0.5f * (box[1] + box[3]);
    static uint64_t field_name_frame = UINT64_MAX, field_name_serial;
    static uint32_t field_name_instances;
    static float name_x, name_y;
    // The projected triangle has a dedicated texture in the XCDE layout
    // resources, distinct from the identically sized action-selector dots.
    const NvnTexture *dot = sprite && count == 6 && inst == 1 &&
        sprite_w == 32 && sprite_h == 32 ? shader_texture_object(1, &fi->tex[0]) : NULL;
    if (dot && dot->format == 0x4d && dot->addr == 0x728a847000ull &&
        st.blend[0][1] == 2 && st.blend[0][2] == 6) {
        bool follows_name = field_name_frame != UINT64_MAX && frame - field_name_frame <= 1 &&
            fabsf(item_cx - name_x) <= 40 && fabsf(item_cy - name_y) <= 58;
        *ax = follows_name ? name_x : item_cx;
        *ay = follows_name ? name_y : npc_marker_anchor_y(r, item_cx, item_cy, fw, fh);
        *group = HUD_SCALE_NPC_NAME;
        return true;
    }
    // The name marker and the action selector use separate 32×32 textures.
    // Nearby dots share the marker's anchor even while the plate is fading.
    bool item_marker = action_dot && box[0] >= 0.15f * fw && box[2] <= 0.88f * fw &&
        box[1] >= 0.20f * fh && box[3] <= 0.86f * fh;
    bool item_nearby = item_marker_frame == frame &&
        fabsf(item_cx - item_x) <= 290 && fabsf(item_cy - item_y) <= 105;
    if (item_marker && action_frame != frame) {
        item_marker_frame = frame;
        item_marker_serial = serial;
        item_x = item_cx;
        item_y = item_cy;
        item_nearby = true;
    }

    bool item_label = item_nearby && glyph_text && layout_text &&
        fabsf(item_cx - item_x) <= 40 && item_y - item_cy >= -4 && item_y - item_cy <= 58;
    if (action_panel) {
        bool follows_selector = item_nearby && serial == item_marker_serial + 1;
        if (action_frame != frame) {
            action_x = follows_selector ? item_x : item_cx;
            action_y = follows_selector ? item_y : item_cy;
        }
        action_frame = frame;
    }
    bool action_detail = action_frame == frame && (world_panel || item_nearby) &&
        (glyph_text || (sprite_w == 512 && sprite_h == 256));
    if (item_label && !action_detail) {
        // The selector can bob between frames. Keep that motion on the
        // selector and anchor the name to its own layout origin.
        *ax = fmaf(0.5f * st.viewport[0][2], m[3] + 1.0f, st.viewport[0][0]);
        *ay = fmaf(0.5f * st.viewport[0][3], 1.0f - m[7], st.viewport[0][1]);
        *group = HUD_SCALE_INTERACTION;
        return true;
    }
    if (item_marker || action_panel || action_detail) {
        bool follows_action = action_panel || action_detail || (item_marker && action_frame == frame);
        *ax = follows_action ? action_x : item_x;
        *ay = follows_action ? action_y : item_y;
        *group = HUD_SCALE_INTERACTION;
        return true;
    }
    // The field marker atlas draws icons over world positions.
    bool field_marker = vs == 0x8035ea9b9af67e59ull && fs == 0xb46dac89bce794eaull &&
                        ntex == 1 && inst == 1 && count == 4 &&
                        tex_wh[1][0][0] == 672 && tex_wh[1][0][1] == 384;
    // The target reticle uses native-size world sprites, including rotated arms.
    // The centre layers follow the world marker in draw order.
    static unsigned target_center_size;
    static uint64_t target_marker_frame = UINT64_MAX;
    float bw = box[2] - box[0], bh = box[3] - box[1];
    bool enemy_symbol = vs == 0x8035ea9b9af67e59ull && fs == 0xb46dac89bce794eaull &&
        ntex == 1 && count == 4 && tex_wh[1][0][0] == 160 && tex_wh[1][0][1] == 40 &&
        ui_scale_enemy_icon_size(bw, bh, 16);
    if (field_marker || enemy_symbol) {
        target_center_size = 40;
        target_marker_frame = frame;

    }
    unsigned tw = tex_wh[1][0][0], th = tex_wh[1][0][1];
    bool arm_texture = (tw == 48 && th == 80) || (tw == 80 && th == 48);
    bool arm_box = (fabsf(bw - 48) < 0.5f && fabsf(bh - 80) < 0.5f) ||
                   (fabsf(bw - 80) < 0.5f && fabsf(bh - 48) < 0.5f);
    bool enemy_marker = (tw == 56 && th == 56 && ui_scale_enemy_icon_size(bw, bh, 44.8f)) ||
                        (tw == 64 && th == 24 && bw > bh && bh > 0 &&
                         bw <= 64.5f && bh <= 24.5f);
    bool reticle_sprite = sprite && inst == 1 && count == 6;
    // An edge target can draw the dot even when its marker is clipped.
    if (reticle_sprite && tw == 40 && th == 40 &&
        (box[0] <= 0 || box[2] >= fw || box[1] <= 0 || box[3] >= fh)) {
        target_marker_frame = frame;
        target_center_size = 40;
    }
    bool target_center = false;
    if (target_marker_frame == frame && !field_marker && !enemy_symbol && target_center_size) {
        target_center = ui_scale_target_center(&target_center_size,
                                               reticle_sprite ? tw : 0, th, bw, bh);
    }
    // The 144 px texture also draws both diamond layers without the outer
    // square. Match them to the reticle centre or the outer square.
    static uint64_t target_square_frame = UINT64_MAX;
    static float target_square_cx, target_square_cy;
    bool target_outer_square = reticle_sprite && tw == 304 && th == 304;
    float cx = 0.5f * (box[0] + box[2]), cy = 0.5f * (box[1] + box[3]);
    if (target_outer_square || target_center) {
        target_square_frame = frame;
        target_square_cx = cx;
        target_square_cy = cy;
    }
    bool target_diamond = tw == 144 && th == 144 && target_square_frame == frame &&
                               fabsf(cx - target_square_cx) < 1 && fabsf(cy - target_square_cy) < 1;
    bool target_arrows = reticle_sprite && tw == 128 && th == 176;
    bool target_arm = reticle_sprite && arm_texture && arm_box;
    bool target_reticle = reticle_sprite && (target_arm || target_center || target_outer_square || target_diamond);
    static uint64_t enemy_badge_frame = UINT64_MAX;
    static float enemy_badge_cx, enemy_badge_cy;
    if (reticle_sprite && enemy_marker && tw == 56 && !target_center) {
        enemy_badge_frame = frame;
        enemy_badge_cx = cx;
        enemy_badge_cy = cy;
    }
    bool enemy_badge_piece = (reticle_sprite && enemy_marker) || enemy_symbol;
    if (field_marker || target_arrows || target_reticle || enemy_badge_piece) {
        *ax = cx;
        *ay = cy;
        if (target_reticle) {
            *group = HUD_SCALE_TARGET;
            if (target_square_frame == frame) {
                *ax = target_square_cx;
                *ay = target_square_cy;
            }
        } else if (enemy_badge_piece) {
            *group = HUD_SCALE_ENEMY_MARKER;
            if (enemy_badge_frame == frame && fabsf(cx - enemy_badge_cx) <= 48 &&
                fabsf(cy - enemy_badge_cy) <= 48) {
                *ax = enemy_badge_cx;
                *ay = enemy_badge_cy;
            }
        } else {
            *group = target_arrows ? HUD_SCALE_AGGRO : HUD_SCALE_WORLD_MARKER;
        }
        return true;
    }
    // Projected overlays use screen-space quads. Scaling around each draw's
    // position keeps it over the actor as the camera moves.
    bool battle_digits = vs == 0x8035ea9b9af67e59ull && fs == 0xb46dac89bce794eaull &&
                         ntex == 1 && inst == 1 && count == 4 && tw == 792 && th == 88;
    // Critical flares and ordinary impact effects precede their digits.
    static uint64_t impact_frame = UINT64_MAX, impact_serial;
    static float impact_x, impact_y;
    static uint64_t critical_frame = UINT64_MAX, critical_serial;
    static float critical_x, critical_y;
    bool critical_base = reticle_sprite && tw == 392 && th == 256;
    bool impact_follow = impact_frame == frame && serial == impact_serial + 1;
    bool impact = critical_base || (reticle_sprite && tw == 232 && th == 232) ||
        (impact_follow && reticle_sprite &&
         ((tw == 312 && th == 264) || (tw == 112 && (th == 96 || th == 80))));
    if (impact || rose_atlas) {
        if (!impact || !impact_follow) {
            impact_x = cx;
            impact_y = cy;
        }
        if (impact) {
            impact_frame = frame;
            impact_serial = serial;
            if (critical_base) {
                critical_frame = frame;
                critical_serial = serial;
                critical_x = impact_x;
                critical_y = impact_y;
            }
        }
        *ax = impact_x;
        *ay = impact_y;
        *group = impact ? HUD_SCALE_COMBAT_TEXT : HUD_SCALE_ENEMY_EFFECTS;
        return true;
    }
    bool combat_result = glyph_text && vs == 0x1ab787fcb8842a77ull && fs == 0x8cb487e7c14cf9bbull &&
        tw == 1852 && th == 2196 && inst >= 4 && inst <= 6 &&
        (target_square_frame == frame || target_marker_frame == frame) && cx >= 0.12f * fw && cx <= 0.88f * fw &&
        cy >= 0.13f * fh && cy <= 0.75f * fh;
    NvnTexture *arrow = window_tile && tw == 32 && th == 32 ? shader_texture_object(1, &fi->tex[0]) : NULL;
    bool status_arrow = arrow && arrow->format == 0x4d;
    static uint64_t floating_status_frame = UINT64_MAX, floating_status_serial;
    static float floating_status_x, floating_status_y;
    if (status_arrow) {
        if (floating_status_frame != frame || floating_status_serial + 1 != serial) {
            floating_status_x = cx;
            floating_status_y = cy;
        }
        floating_status_frame = frame;
        floating_status_serial = serial;
    }
    bool status_text = glyph_text && layout_text && floating_status_frame == frame &&
        serial == floating_status_serial + 1 &&
        fabsf(box[0] - floating_status_x) <= 110 && fabsf(cy - floating_status_y) <= 48;
    if (status_text) floating_status_serial = serial;
    bool status_icon = vs == 0x8035ea9b9af67e59ull && fs == 0xb46dac89bce794eaull &&
        ntex == 1 && inst == 1 && count == 4 && tw == 144 && th == 48 &&
        floating_status_frame == frame && serial == floating_status_serial + 1;
    if (battle_digits || combat_result || status_arrow || status_text || status_icon) {
        *ax = floating_status_x;
        *ay = floating_status_y;
        if (battle_digits || combat_result) {
            // Each digit has its own translation. Adjacent digits on the
            // same baseline must share the first digit's anchor.
            static uint64_t digit_frame = UINT64_MAX, previous_digit_serial;
            static float digit_x, digit_y, previous_digit_x, previous_digit_y;
            static bool previous_was_result;
            if (digit_frame != frame || serial != previous_digit_serial + 1 ||
                previous_was_result != combat_result || fabsf(cx - previous_digit_x) > 48 ||
                fabsf(cy - previous_digit_y) > 6) {
                digit_x = battle_digits && impact_follow ? impact_x : cx;
                digit_y = battle_digits && impact_follow ? impact_y : cy;
                // The first glyph can be well left of center on a long
                // number. Compare the entire digit run with the flare.
                if (battle_digits && critical_frame == frame && serial - critical_serial <= 24) {
                    float bounds[4], number_x = cx, number_y = cy;
                    memcpy(bounds, box, sizeof bounds);
                    ui_probe_anchor(r, fi, &number_x, &number_y, bounds);
                    if (fabsf(number_x - critical_x) <= 24 && fabsf(number_y - critical_y) <= 16) {
                        digit_x = critical_x;
                        digit_y = critical_y;
                        critical_frame = UINT64_MAX;
                    } else {
                        digit_x = number_x;
                        digit_y = number_y;
                    }
                }
            }
            previous_was_result = combat_result;
            digit_frame = frame;
            previous_digit_serial = serial;
            previous_digit_x = cx;
            previous_digit_y = cy;
            *ax = digit_x;
            *ay = digit_y;
        }
        *group = HUD_SCALE_COMBAT_TEXT;
        return true;
    }
    bool overhead_bar = reticle_sprite && tw == 56 && th == 24;
    static uint64_t overhead_bar_frame = UINT64_MAX;
    static float overhead_bar_x, overhead_bar_y;
    if (overhead_bar) {
        overhead_bar_frame = frame;
        overhead_bar_x = cx;
        overhead_bar_y = cy;
    }
    bool overhead_glow = reticle_sprite && tw == 24 && th == 24 &&
                         overhead_bar_frame == frame && fabsf(cx - overhead_bar_x) <= 24 &&
                         fabsf(cy - overhead_bar_y) <= 4;
    if (reticle_sprite && ((tw == 48 && th == 48) || (tw == 152 && th == 64) ||
                           (tw == 184 && th == 80))) {
        const NvnTexture *highlight = shader_texture_object(1, &fi->tex[0]);
        uint64_t addr = highlight && highlight->format == 0x4d ? highlight->addr : 0;
        bool world_spell = addr == 0x728941c000ull || addr == 0x728941e000ull ||
                           addr == 0x7289420000ull || addr == 0x7289425000ull;
        bool party_spell = addr == 0x7289246000ull || addr == 0x728924f000ull ||
                           addr == 0x7289258000ull || addr == 0x728925a000ull || addr == 0x728925c000ull;
        if (world_spell || party_spell) {
            bool follows_bar = overhead_bar_frame == frame &&
                fabsf(cx - overhead_bar_x) <= 150 && fabsf(cy - overhead_bar_y) <= 64;
            *ax = party_spell ? 0 : follows_bar ? overhead_bar_x : cx;
            *ay = party_spell ? 0 : follows_bar ? overhead_bar_y : cy;
            *group = HUD_SCALE_SPELL_TARGET;
            return true;
        }
    }
    if (overhead_bar || overhead_glow) {
        *ax = overhead_bar_x;
        *ay = overhead_bar_y;
        *group = HUD_SCALE_WORLD_HP;
        return true;
    }
    // A projected NPC name can fade in before its interaction marker.
    // Match the compact field label and keep its glow and glyphs together.
    bool field_name = glyph_text && layout_text && tw == 2052 && th == 2144 &&
        target_square_frame != frame &&
        cx >= 0.15f * fw && cx <= 0.88f * fw && cy >= 0.20f * fh && cy <= 0.72f * fh &&
        bw > 0 && bw <= 0.36f * fw && bh > 0 && bh <= 0.065f * fh &&
        (fs == 0xa273bfef2c460957ull || fs == 0x01d12398c94b9eefull || fs == 0x8cb487e7c14cf9bbull);
    if (field_name) {
        if (field_name_frame != frame || serial != field_name_serial + 1 ||
            inst != field_name_instances || fabsf(cx - name_x) > 8 || fabsf(box[3] - name_y) > 8) {
            name_x = cx;
            name_y = box[3];
        }
        field_name_frame = frame;
        field_name_serial = serial;
        field_name_instances = inst;
        *ax = name_x;
        *ay = name_y;
        *group = HUD_SCALE_NPC_NAME;
        return true;
    }
    bool ok = !world_panel && !action_dot && ui_scale_frame_anchor(&uf, box, fw, fh, ax, ay);
    if (ok) {
        if (*ax == 0 && *ay == 0) *group = HUD_SCALE_PARTY;
        else if (*ax == fw && *ay == 0)
            *group = box[1] >= 0.30f * fh ? HUD_SCALE_COMMANDS : HUD_SCALE_MAP;
        else if (*ax == 0.5f * fw && *ay == 0) *group = HUD_SCALE_ENEMY;
        else if (*ay == fh) {
            if (*ax == 0.5f * fw && (uf.arts || uf.arts_prev)) *group = HUD_SCALE_ARTS;
            else if (*ax == fw && story_memo_frame == frame) *group = HUD_SCALE_MEMO;
        }
    }
    // XCDE_UI_SCALE_TRACE=<frame>[,<n>]: the anchors of n frames (default 120) from that frame, without the debug dumps
    static long tr_at = -1, tr_n = 120;
    if (tr_at < 0) { const char *e = getenv("XCDE_UI_SCALE_TRACE"); tr_at = e ? atol(e) : 0; if (e && strchr(e, ',')) tr_n = atol(strchr(e, ',') + 1); }
    uint64_t now = renderer_present_count();
    if ((g_debug_frame && getenv("XCDE_UI_SCALE_LOG")) || (tr_at && now >= (uint64_t)tr_at && now < (uint64_t)(tr_at + tr_n))) {
        unsigned pres = 0;  // (the units that sample the window texture)
        for (int i = 0; i < ntex && i < 32; i++) pres |= (unsigned)tex_presented[1][i] << i;
        LOG("[ui-scale] f %llu vs %llx fs %016llx inst %u count %u box %.1f %.1f %.1f %.1f -> %s %.0f %.0f window tex %x\n",
            (unsigned long long)now, (unsigned long long)st.program->stages[0].code_addr,
            (unsigned long long)st.program->stages[1].code_hash, inst, count, box[0], box[1], box[2], box[3],
            ok ? "anchor" : "full", ok ? *ax : 0, ok ? *ay : 0, pres);
    }
    return ok;
}

// [XCDE] GitHub #121: scene reads under a shrunk HUD element. Some HUD pieces show the scene behind them: the
// "Location" popup renders its panel into a texture of its own while sampling the window texture at the panel's place,
// and frosted pieces sample the window texture under themselves. Their sample positions come from the game's full-size
// layout, so a shrunk piece showed the scene of its old, larger place (a magnified, shifted slab of the scene). Those
// draws read a copy of the window texture moved the same way: copy(p) = window(s * p + (1 - s) * A), A the piece's
// anchor in window pixels - what is now under each point of the piece.
typedef struct { NvnTexture *t; float ax, ay, s; uint64_t frame; } UiBackdropUse;
static UiBackdropUse ui_bd_use[16];  // render targets a shrunk HUD draw showed (their anchors), last frames
static void ui_backdrop_note(NvnTexture *t, float ax, float ay, float s) {
    uint64_t now = renderer_present_count();
    int k = 0;
    for (int i = 0; i < 16; i++) {
        if (ui_bd_use[i].t == t) { k = i; break; }
        if (ui_bd_use[i].frame < ui_bd_use[k].frame) k = i;
    }
    ui_bd_use[k] = (UiBackdropUse){t, ax, ay, s, now};
}
static const UiBackdropUse *ui_backdrop_find(NvnTexture *t) {
    uint64_t now = renderer_present_count();
    for (int i = 0; i < 16; i++)
        if (t && ui_bd_use[i].t == t && now - ui_bd_use[i].frame <= 2) return &ui_bd_use[i];
    return NULL;
}
static VkImageView ui_backdrop_view(NvnTexture *win, float s, float ax, float ay) {
    static TexBackend d;
    static VkImageView view;
    static uint32_t view_gen;
    extern uint32_t vk_view_gen;
    TexBackend *src = vk_tex(naliases ? alias_read(win) : win, false);
    if (!src || !src->image || src->samples > 1 || (src->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) return VK_NULL_HANDLE;
    if (d.image && (d.width != src->width || d.height != src->height || d.format != src->format)) {
        vk_views_forget(&d);
        vk_defer_image(d.image, d.mem);
        d.image = VK_NULL_HANDLE; d.mem = VK_NULL_HANDLE; view = VK_NULL_HANDLE;
    }
    bool was_in_pass = in_pass;
    float sv_sx = vp_sx, sv_sy = vp_sy, sv_ox = vp_ox, sv_oy = vp_oy;
    uint8_t sv_wide = vp_wide;
    vk_end_pass();
    st.rt_dirty = true;
    VkCommandBuffer cb = vk_cmd();
    if (!d.image) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = src->format,
                                .extent = {src->width, src->height, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d.image, &d.mem, NULL));
        d.format = src->format; d.width = src->width; d.height = src->height; d.depth = 1; d.layers = 1; d.levels = 1;
        d.samples = 1; d.aspect = src->aspect; d.base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(cb, d.image, d.aspect);
    }
    vk_full_barrier(cb);
    float w = (float)src->width, h = (float)src->height, x0 = (1 - s) * ax, y0 = (1 - s) * ay;
    VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                      .srcOffsets = {{(int32_t)lroundf(x0), (int32_t)lroundf(y0), 0}, {(int32_t)lroundf(x0 + s * w), (int32_t)lroundf(y0 + s * h), 1}},
                      .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                      .dstOffsets = {{0, 0, 0}, {(int32_t)src->width, (int32_t)src->height, 1}}};
    gp_mark(cb, "hud scale backdrop %ux%u", src->width, src->height);
    vk_tex_transition(cb, src, VK_IMAGE_LAYOUT_GENERAL);
    vk_watch(d.image, "ui_backdrop_view vkCmdBlitImage");
    vkCmdBlitImage(cb, src->image, VK_IMAGE_LAYOUT_GENERAL, d.image, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
    vk_full_barrier(cb);
    if (was_in_pass) {
        begin_pass();
        vp_sx = sv_sx; vp_sy = sv_sy; vp_ox = sv_ox; vp_oy = sv_oy; vp_wide = sv_wide;
    }
    if (!view || view_gen != vk_view_gen) {
        static const VkComponentMapping id = {0};
        view = vk_image_view(&d, VK_IMAGE_VIEW_TYPE_2D, d.format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
        view_gen = vk_view_gen;
    }
    return view;
}

// [XCDE] GitHub #30: is the current draw a piece of the character menus' 3D stage (see draw_, viewport)?
static bool menu_stage_draw(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("XCDE_MENU_ROOM_STRETCH"); on = !e || atoi(e) != 0; }
    if (!on) return false;
    static uint64_t room_frame = ~0ull;
    uint64_t vh = st.program->stages[0].code_hash, fh = st.program->stages[1].code_hash;
    if (vh == 0x819e5a77f05e6b53ull && fh == 0xabbca1f7a525f972ull) {  // the room itself
        room_frame = renderer_present_count();
        return true;
    }
    if (room_frame != renderer_present_count()) return false;
    // (the G-buffer pieces, then the glowing layer added over the lit image - the bright back wall)
    static const uint64_t piece_vs[] = {0xf76418d1a58d9943ull, 0xdb75688f5366d5e7ull, 0x683e790278299336ull, 0x65ac31de96c7b34full,
                                        0x4c582707c459b5ffull, 0x4dc566d48be006d9ull, 0x2c38457d6866d5e7ull, 0xc89f5b7c1e98aebcull,
                                        0x3e42ace2a8a03437ull};
    for (size_t i = 0; i < sizeof piece_vs / sizeof piece_vs[0]; i++)
        if (vh == piece_vs[i]) return true;
    return false;
}

// Depth-writing, unblended color draws are the opaque candidates for this A/B test.
// Both batchers retain guest order and only merge adjacent compatible commands.
static uint64_t opaque_batch_index_limit(uint32_t mode, const Prog *pr) {
    uint64_t triangles = opaque_batch_max_triangles;
    if (!triangles || (mode != 4 && mode != 5) || st.prim_restart ||
        !st.rt.depth || !st.ds[0] || !st.ds[1] || st.color_state[1] != 3 || !pr->fi)
        return UINT64_MAX;
    bool has_color = false;
    for (int i = 0; i < st.rt.ncolor; i++) {
        if (!st.rt.color[i] || !((st.channel_mask >> (4 * i)) & 0xf) || !((pr->fi->out_mask >> (4 * i)) & 0xf)) continue;
        if (st.color_state[0] & (1u << i)) return UINT64_MAX;
        has_color = true;
    }
    if (!has_color) return UINT64_MAX;
    return mode == 4 ? 3 * triangles + 2 : triangles + 2;
}

static bool opaque_depth_bucket(const Prog *pr, const PipeKey *key) {
    if (oq_counting || !pass_depth || pass_samples != 1 || !ss.dt || !ss.dw || ss.sten ||
        !st.rt.ncolor || !ss.wmask_n || st.color_state[0] || st.color_state[1] != 3 ||
        key->a2c || pr->no_fs || pr->gi || pr->fi->writes_depth || nfeedback || draw_feedback_mask)
        return false;
    if (!((st.ds[2] == 4 && ss.dop == VK_COMPARE_OP_LESS_OR_EQUAL) ||
          (st.ds[2] == 7 && ss.dop == VK_COMPARE_OP_GREATER_OR_EQUAL))) return false;
    for (uint32_t i = 0; i < ss.wmask_n; i++) {
        if (!ss.wmask[i]) continue;
        if ((ss.wmask[i] & (pr->fi->out_mask >> (4 * i))) != ss.wmask[i]) return false;
    }
    return true;
}

static bool material_program(Prog *program) {
    if (program->material_tried) return program->material_layout != VK_NULL_HANDLE;
    program->material_tried = true;
    const VkPhysicalDeviceLimits *limits = &g_vk.props.limits;
    uint32_t textures = (uint32_t)program->fi->ntex;
    uint32_t count = textures * MATERIAL_DRAWS;
    uint32_t fragment_resources = program->set_bind_cnt[1] + count + 1;
    uint32_t samplers = count, storage = 1, fragment_storage = 1;
    for (int i = 0; i < program->nbinds; i++) {
        samplers += program->binds[i].type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        if (program->binds[i].type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
            storage++;
            fragment_storage += program->binds[i].set == 1;
        }
    }
    if (limits->maxBoundDescriptorSets < 3 || samplers > limits->maxDescriptorSetSamplers ||
        samplers > limits->maxDescriptorSetSampledImages ||
        count + textures > limits->maxPerStageDescriptorSamplers ||
        count + textures > limits->maxPerStageDescriptorSampledImages ||
        storage > limits->maxDescriptorSetStorageBuffers ||
        fragment_storage > limits->maxPerStageDescriptorStorageBuffers ||
        fragment_resources > limits->maxPerStageResources) return false;
    uint32_t locations = limits->maxVertexOutputComponents / 4;
    if (locations > limits->maxFragmentInputComponents / 4) locations = limits->maxFragmentInputComponents / 4;
    uint32_t used = program->vi->out_mask | program->fi->attr_mask;
    uint32_t location = 0;
    for (; location < 32 && (used & (1u << location)); location++) {}
    // The renderer can reserve locations above the guest varying table for its own effects.
    if (location >= locations || location >= 32) return false;

    char *vs, *fs;
    if (!material_shader_sources(program->vi->msl, program->fi->msl, location, textures, &vs, &fs))
        return false;
    VkShaderModule vertex = vk_compile_glsl(vs, STAGE_VERTEX, "material vertex");
    VkShaderModule fragment = vertex ? vk_compile_glsl(fs, STAGE_FRAGMENT, "material fragment") : VK_NULL_HANDLE;
    free(vs);
    free(fs);
    VkDescriptorSetLayout material = VK_NULL_HANDLE;
    if (fragment) {
        VkDescriptorSetLayoutBinding bindings[] = {
            {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, count, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        };
        VkDescriptorSetLayoutCreateInfo set = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .bindingCount = 2, .pBindings = bindings};
        if (vkCreateDescriptorSetLayout(g_vk.dev, &set, NULL, &material) == VK_SUCCESS) {
            VkDescriptorSetLayout sets[] = {program->set_layout[0], program->set_layout[1], material};
            VkPipelineLayoutCreateInfo layout = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                .setLayoutCount = 3, .pSetLayouts = sets};
            if (vkCreatePipelineLayout(g_vk.dev, &layout, NULL, &program->material_layout) == VK_SUCCESS) {
                program->material_vs = vertex;
                program->material_fs = fragment;
                program->material_set = material;
                return true;
            }
            vkDestroyDescriptorSetLayout(g_vk.dev, material, NULL);
        }
    }
    if (fragment) vkDestroyShaderModule(g_vk.dev, fragment, NULL);
    if (vertex) vkDestroyShaderModule(g_vk.dev, vertex, NULL);
    return false;
}

static bool material_eligible(const Prog *program) {
    const ShaderInfo *frag = program->fi;
    if (!program->material_source || !frag->ntex || frag->ntex > MATERIAL_TEXTURES ||
        frag->writes_depth || program->has_scaled_gather || !in_pass || !pass_depth ||
        !ss.dt || !ss.dw || st.color_state[0] || st.color_state[1] != 3 ||
        naliases || nfeedback || pass_nfeedback || g_draw_wide_remap || g_hr.on) return false;
    for (int i = 0; i < frag->ntex; i++) {
        const ShaderTexture *texture = &frag->tex[i];
        if (texture->type != TEXTYPE_2D || texture->is_uint || texture->shadow || texture->is_image ||
            texture->bindless || texture->handle_offset < 0x20 || texture->handle_offset >= 0x120 ||
            (texture->handle_offset & 7)) return false;
    }
    return true;
}

static bool material_row(ShaderInfo *fragment, const uint64_t handles[32], VkDescriptorImageInfo *row) {
    if (!st.tpool || !st.spool) return false;
    for (int i = 0; i < fragment->ntex; i++) {
        uint64_t handle = handles[(fragment->tex[i].handle_offset - 0x20) / 8];
        uint32_t image_index = handle & 0xfffff;
        uint32_t sampler_index = (handle >> 20) & 0xfff;
        if (!handle || image_index >= (uint32_t)st.tpool->count ||
            sampler_index >= (uint32_t)st.spool->count) return false;
        const NvnTexEntry *entry = &((NvnTexEntry *)st.tpool->entries)[image_index];
        NvnTexture *texture = entry->tex;
        TexBackend *backend = texture ? texture->backend : NULL;
        // Looking ahead must never create an image, upload pixels or end rendering.
        if (!backend || !vk_texture_sample_ready(backend) || backend->dynamic ||
            backend->gpu_owned || backend->scalable || backend->presented ||
            backend->w_epoch || backend->base_type != VK_IMAGE_VIEW_TYPE_2D || backend->samples != 1 ||
            backend->aspect != VK_IMAGE_ASPECT_COLOR_BIT ||
            (backend->cur_layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL &&
             backend->cur_layout != VK_IMAGE_LAYOUT_GENERAL)) return false;
        uint32_t format = entry->has_view && (entry->view.setmask & 4) ? entry->view.format : texture->format;
        if (nvn_fmt_flags(format) & 7u) return false;
        float scale[2];
        uint32_t wh[2];
        texture_info_handle(1, fragment, i, handle, &row[i], scale, wh);
        if (scale[0] != 1.0f || scale[1] != 1.0f) return false;
    }
    return true;
}

static bool material_pipeline(Pipe *pipe) {
    Prog *program = pipe->k.prog;
    if (!material_program(program)) return false;
    if (!pipe->material_pipe_tried) {
        pipe->material_pipe_tried = true;
        if (pipeline_whole_variant(&pipe->k, 0, false, true, &pipe->material_pipe) != VK_SUCCESS)
            pipe->material_pipe = VK_NULL_HANDLE;
    }
    return pipe->material_pipe != VK_NULL_HANDLE;
}

static VkDescriptorSet material_set(Prog *program, VkDescriptorImageInfo *images, uint32_t draws,
                                    VkDescriptorBufferInfo material_ids) {
    uint32_t textures = (uint32_t)program->fi->ntex;
    // Fully initialize the descriptor array. The tail is unused by the MDI.
    for (uint32_t i = draws; i < MATERIAL_DRAWS; i++)
        memcpy(images + i * textures, images, textures * sizeof *images);
    VkDescriptorSet set = vk_alloc_set(program->material_set);
    VkWriteDescriptorSet writes[] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
         .dstBinding = 0, .descriptorCount = MATERIAL_DRAWS * textures,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = images},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
         .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
         .pBufferInfo = &material_ids},
    };
    vkUpdateDescriptorSets(g_vk.dev, 2, writes, 0, NULL);
    return set;
}

static bool mdi_same_stage(const NvnShaderStage *a, const NvnShaderStage *b) {
    return a->code_addr == b->code_addr && a->code_copy == b->code_copy &&
        a->code_hash == b->code_hash && a->const_size == b->const_size && a->const_offset == b->const_offset;
}

static bool mdi_same_program(const NvnProgram *a, const NvnProgram *b) {
    if (a == b) return true;
    if (!a || !b || a->stage_mask != b->stage_mask) return false;
    for (uint32_t stages = a->stage_mask & 0x3fu; stages; stages &= stages - 1) {
        unsigned stage = __builtin_ctz(stages);
        if (!mdi_same_stage(&a->stages[stage], &b->stages[stage])) return false;
    }
    return true;
}

enum {
    CULL_BUCKET = 256,
    CULL_MAX_INSTANCES = 1024,
    CULL_COUNT_OFFSET = 2 * CULL_BUCKET * sizeof(uint32_t),
    CULL_COLOR_OFFSET = CULL_COUNT_OFFSET + sizeof(uint32_t),
    CULL_DEPTH_OFFSET = CULL_COLOR_OFFSET + CULL_BUCKET * sizeof(VkDrawIndexedIndirectCommand),
    CULL_BYTES = CULL_DEPTH_OFFSET + CULL_BUCKET * sizeof(VkDrawIndexedIndirectCommand),
    CULL_MATERIAL_OFFSET = CULL_BYTES + 63 * sizeof(uint32_t),
    CULL_MATERIAL_BYTES = CULL_BUCKET * sizeof(uint32_t),
    CULL_ARENA_BYTES = 4 * 1024 * 1024,
};
_Static_assert(sizeof(VkDrawIndexedIndirectCommand) == 20, "compute indirect layout");

static bool cull_init(void) {
    if (g_vk.props.limits.maxPerStageDescriptorStorageBuffers < 5 ||
        g_vk.props.limits.maxDescriptorSetStorageBuffers < 5) return false;
    static bool tried;
    if (tried) return cull_pipeline != VK_NULL_HANDLE;
    tried = true;
    VkDescriptorSetLayoutBinding bindings[5];
    for (uint32_t i = 0; i < 5; i++)
        bindings[i] = (VkDescriptorSetLayoutBinding){i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo set = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 5, .pBindings = bindings};
    if (vkCreateDescriptorSetLayout(g_vk.dev, &set, NULL, &cull_set_layout) != VK_SUCCESS) return false;
    VkPushConstantRange push = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(uint32_t)};
    VkPipelineLayoutCreateInfo layout = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &cull_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &push};
    if (vkCreatePipelineLayout(g_vk.dev, &layout, NULL, &cull_layout) == VK_SUCCESS) {
        size_t words;
        uint32_t *code = vk_glsl_to_spirv(draw_cull_glsl, STAGE_COMPUTE, "opaque draw cull", &words);
        if (code) {
            VkShaderModule module = vk_module(code, words);
            free(code);
            VkComputePipelineCreateInfo pipeline = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                          .module = module, .pName = "main"}, .layout = cull_layout};
            if (module) {
                VkResult result = vkCreateComputePipelines(g_vk.dev, VK_NULL_HANDLE, 1, &pipeline, NULL, &cull_pipeline);
                vkDestroyShaderModule(g_vk.dev, module, NULL);
                if (result == VK_SUCCESS) return true;
                if (cull_pipeline) vkDestroyPipeline(g_vk.dev, cull_pipeline, NULL);
                cull_pipeline = VK_NULL_HANDLE;
            }
        }
        vkDestroyPipelineLayout(g_vk.dev, cull_layout, NULL);
        cull_layout = VK_NULL_HANDLE;
    }
    vkDestroyDescriptorSetLayout(g_vk.dev, cull_set_layout, NULL);
    cull_set_layout = VK_NULL_HANDLE;
    LOG("[gpu-draw] could not create the culling pipeline\n");
    return false;
}

static VkDescriptorBufferInfo cull_output(uint64_t align, VkDeviceSize bytes) {
    typeof(cull_arena[0]) *arena = &cull_arena[cur_sub];
    uint64_t seq = vk_pending_seq();
    if (arena->seq != seq) { arena->used = 0; arena->seq = seq; }
    uint64_t offset = (arena->used + align - 1) & ~(align - 1);
    if (offset + bytes > CULL_ARENA_BYTES) return (VkDescriptorBufferInfo){0};
    if (!arena->buffer) {
        VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = CULL_ARENA_BYTES,
            .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo allocation = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
            .requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT};
        if (vmaCreateBuffer(g_vk.vma, &info, &allocation, &arena->buffer, &arena->memory, NULL) != VK_SUCCESS)
            return (VkDescriptorBufferInfo){0};
    }
    arena->used = offset + bytes;
    return (VkDescriptorBufferInfo){arena->buffer, offset, bytes};
}

static bool cull_attrib(const PipeKey *key, uint32_t attr, uint32_t data[4], uint64_t heap_size) {
    if (!(key->attr_mask & (1u << attr)) || key->prog->vkey.attr_kind[attr]) return false;
    uint32_t stream = key->attr_bind[attr], offset = key->attr_off[attr], bytes, flags = 0;
    if (stream >= 16 || !(ss.vb_known & (1u << stream)) || ss.vb[stream] != gmem_buf ||
        key->divisor[stream] > 1) return false;
    switch ((VkFormat)key->attr_fmt[attr]) {
    case VK_FORMAT_R32G32B32_SFLOAT: bytes = 12; break;
    case VK_FORMAT_R32G32B32A32_SFLOAT: bytes = 16; break;
    case VK_FORMAT_R16G16B16A16_SNORM: bytes = 8; break;
    case VK_FORMAT_R16G16B16A16_SFLOAT: bytes = 8; flags = 64; break;
    default: return false;
    }
    uint64_t base = ss.vo[stream], size = ss.vsz[stream];
    if (base >= heap_size) return false;
    if (size > heap_size - base) size = heap_size - base;
    if ((base + offset) % 4 || key->stride[stream] % 4 || size < offset + bytes) return false;
    data[0] = (uint32_t)(base + offset);
    data[1] = key->stride[stream];
    data[2] = (uint32_t)(size - offset);
    data[3] = bytes | flags | (key->divisor[stream] ? 32u : 0u);
    return true;
}

// Reuse a conservative box for every bucket reading this position binding.
static CullMesh *cull_mesh(Sub *submission, const uint32_t pos[4], VkDeviceSize align) {
    for (uint32_t i = 0; i < submission->cull_meshes; i++) {
        CullMesh *mesh = &submission->meshes[i];
        if (mesh->geometry == gmem_buf && memcmp(mesh->position, pos, sizeof mesh->position) == 0) {
            gpu_draw_bounds_hits++;
            return mesh;
        }
    }
    uint32_t vertices = pos[1] ? 1 + (pos[2] - 12) / pos[1] : 1;
    if (submission->cull_meshes == CULL_JOBS_PER_SUBMIT || vertices > CULL_MESH_VERTICES ||
        vertices > CULL_VERTICES_PER_SUBMIT - submission->cull_vertices) return NULL;
    VkDescriptorBufferInfo bounds = cull_output(align, CULL_BOUNDS_BYTES);
    if (!bounds.buffer) return NULL;
    CullMesh *mesh = &submission->meshes[submission->cull_meshes++];
    *mesh = (CullMesh){.geometry = gmem_buf, .bounds = bounds,
        .groups = (vertices + CULL_VERTICES_PER_GROUP - 1) / CULL_VERTICES_PER_GROUP};
    memcpy(mesh->position, pos, sizeof mesh->position);
    submission->cull_vertices += vertices;
    gpu_draw_mesh_bounds++;
    return mesh;
}

static bool cull_overlaps_writes(const Sub *submission, uint64_t begin, uint64_t size) {
    uint64_t end = begin + size;
    for (uint32_t i = 0; i < submission->cull_writes; i++) {
        const CullWrite *write = &submission->writes[i];
        if (begin < write->end && write->begin < end) return true;
    }
    return false;
}

static void record_cull_geometry(Sub *submission) {
    if (!submission->geometry_copies) return;
    if (!pt_init_for(true)) {
        submission->geometry_cached_count = 0;
        for (uint32_t i = 0; i < submission->geometry_copies; i++)
            gpu_geometry_bytes += submission->geometry_ranges[i].size;
        vkCmdCopyBuffer(vk_upload_cmd(), submission->geometry_source, submission->geometry,
            submission->geometry_copies, submission->geometry_ranges);
        return;
    }
    VkBufferCopy copies[CULL_GEOMETRY_COPIES];
    uint32_t count = 0;
    bool same_source = submission->geometry_cached_source == submission->geometry_source;
    for (uint32_t i = 0; i < submission->geometry_copies; i++) {
        VkBufferCopy range = submission->geometry_ranges[i];
        typeof(submission->geometry_cached[0]) *cached = &submission->geometry_cached[i];
        bool same_range = same_source && i < submission->geometry_cached_count &&
            cached->range.srcOffset == range.srcOffset && cached->range.dstOffset == range.dstOffset &&
            cached->range.size == range.size;
        uint32_t prior = same_range ? cached->generation : 0;
        uint32_t generation = 0;
        uint64_t address = HEAP_BASE + range.srcOffset;
        int changed = -1;
        // A GPU write after the last draw can still invalidate the next submission's snapshot.
        if (!submission->cull_unknown_write && !cull_overlaps_writes(submission, address, range.size))
            changed = pages_changed(address, range.size, prior, &generation, true);
        cached->range = range;
        cached->generation = changed < 0 ? 0 : generation;
        if (prior && generation > prior && changed == 0) gpu_geometry_resident_bytes += range.size;
        else {
            copies[count++] = range;
            gpu_geometry_bytes += range.size;
        }
    }
    submission->geometry_cached_source = submission->geometry_source;
    submission->geometry_cached_count = submission->geometry_copies;
    if (count)
        vkCmdCopyBuffer(vk_upload_cmd(), submission->geometry_source, submission->geometry,
            count, copies);
}

static bool cull_geometry_range(Sub *submission, VkDeviceSize offset, VkDeviceSize size,
                                VkDeviceSize *resident) {
    if (!size || offset >= gmem_size || size > gmem_size - offset ||
        submission->cull_unknown_write ||
        cull_overlaps_writes(submission, HEAP_BASE + offset, size) ||
        (submission->geometry_source && submission->geometry_source != gmem_buf)) return false;
    for (uint32_t i = 0; i < submission->geometry_copies; i++) {
        const VkBufferCopy *range = &submission->geometry_ranges[i];
        if (offset >= range->srcOffset && offset - range->srcOffset < range->size &&
            size <= range->size - (offset - range->srcOffset)) {
            *resident = range->dstOffset + (offset - range->srcOffset);
            gpu_geometry_reuses++;
            return true;
        }
    }
    // Keep the alignment of every vertex attribute within the guest binding.
    VkDeviceSize dest = ((submission->geometry_used + 15) & ~15ull) + (offset & 15);
    if (submission->geometry_copies == CULL_GEOMETRY_COPIES ||
        dest >= CULL_GEOMETRY_BYTES || size > CULL_GEOMETRY_BYTES - dest) return false;
    if (!submission->geometry) {
        VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = CULL_GEOMETRY_BYTES,
            .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                     VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
        VmaAllocationCreateInfo allocation = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
            .requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT};
        if (vmaCreateBuffer(g_vk.vma, &info, &allocation, &submission->geometry,
                            &submission->geometry_memory, NULL) != VK_SUCCESS) return false;
    }
    submission->geometry_source = gmem_buf;
    submission->geometry_ranges[submission->geometry_copies++] = (VkBufferCopy){offset, dest, size};
    submission->geometry_used = dest + size;
    *resident = dest;
    return true;
}

typedef struct {
    uint32_t vertex_mask;
    VkDeviceSize vertex[16], index;
    bool has_index;
} CullGeometry;

static CullGeometry cull_geometry(Sub *submission, const PipeKey *key,
                                  VkDrawIndexedIndirectCommand *draws, uint32_t count, uint32_t index_size) {
    CullGeometry geometry = {0};
    uint32_t first = UINT32_MAX;
    uint64_t end = 0, indices = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (draws[i].firstIndex < first) first = draws[i].firstIndex;
        uint64_t last = (uint64_t)draws[i].firstIndex + draws[i].indexCount;
        if (last > end) end = last;
        indices += draws[i].indexCount;
    }
    // Sparse index ranges can span unrelated chunks of the guest heap.
    if (end - first <= 2 * indices &&
        cull_geometry_range(submission, (uint64_t)first * index_size,
                            (end - first) * index_size, &geometry.index)) {
        geometry.has_index = true;
        for (uint32_t i = 0; i < count; i++) draws[i].firstIndex -= first;
    }
    for (uint32_t bindings = key->used_streams & ss.vb_known & 0xffffu; bindings; bindings &= bindings - 1) {
        uint32_t stream = __builtin_ctz(bindings);
        if (!key->divisor[stream] && ss.vb[stream] == gmem_buf &&
            cull_geometry_range(submission, ss.vo[stream], ss.vsz[stream], &geometry.vertex[stream]))
            geometry.vertex_mask |= 1u << stream;
    }
    if (geometry.has_index || geometry.vertex_mask) gpu_geometry_buckets++;
    return geometry;
}

static bool cull_inputs_changed(const Sub *submission, const uint32_t attr[4][4],
                                uint64_t first_instance, uint64_t end_instance) {
    if (submission->cull_unknown_write ||
        cull_overlaps_writes(submission, HEAP_BASE + attr[0][0], attr[0][2])) return true;
    for (uint32_t row = 1; row < 4; row++) {
        const uint32_t *a = attr[row];
        uint32_t bytes = a[3] & 31;
        uint64_t begin = 0, end = bytes;
        if (a[1]) {
            // Out-of-range transforms are kept by the shader without reading the heap.
            uint64_t available = 1 + (a[2] - bytes) / a[1];
            if (first_instance >= available) continue;
            uint64_t last = end_instance < available ? end_instance - 1 : available - 1;
            begin = first_instance * a[1];
            end = last * a[1] + bytes;
        }
        if (cull_overlaps_writes(submission, HEAP_BASE + a[0] + begin, end - begin)) return true;
    }
    return false;
}

static void cull_note_write(Sub *submission, Range range) {
    if (gpu_draw_geometry && range.addr >= HEAP_BASE && range.size && range.addr - HEAP_BASE < HEAP_MAX &&
        range.size <= HEAP_MAX - (range.addr - HEAP_BASE)) {
        uint64_t offset = range.addr - HEAP_BASE;
        for (uint32_t slot = 0; slot < SUBS; slot++) {
            Sub *previous = &subs[slot];
            for (uint32_t i = 0; i < previous->geometry_cached_count; i++) {
                const VkBufferCopy *cached = &previous->geometry_cached[i].range;
                if (offset < cached->srcOffset + cached->size && cached->srcOffset < offset + range.size)
                    previous->geometry_cached[i].generation = 0;
            }
        }
    } else if (gpu_draw_geometry) {
        for (uint32_t slot = 0; slot < SUBS; slot++) subs[slot].geometry_cached_count = 0;
    }
    if (submission->cull_unknown_write) return;
    if (!range.size || range.addr < HEAP_BASE || range.addr - HEAP_BASE >= HEAP_MAX ||
        range.size > HEAP_MAX - (range.addr - HEAP_BASE)) {
        submission->cull_unknown_write = true;
        return;
    }
    CullWrite add = {range.addr, range.addr + range.size};
    for (uint32_t i = 0; i < submission->cull_writes;) {
        CullWrite *other = &submission->writes[i];
        if (add.end < other->begin || other->end < add.begin) {
            i++;
            continue;
        }
        if (other->begin < add.begin) add.begin = other->begin;
        if (other->end > add.end) add.end = other->end;
        *other = submission->writes[--submission->cull_writes];
    }
    if (submission->cull_writes == CULL_WRITES_PER_SUBMIT) {
        submission->cull_unknown_write = true;
        return;
    }
    submission->writes[submission->cull_writes++] = add;
}

static Range sparse_point_write_range(const PipeKey *key, uint32_t mode) {
    // These two fingerprinted shaders use unsigned a1.w to choose a 32-byte
    // record relative to storage slot 0. Bound the address by the actual input
    // format, including legal values outside the game's nominal allocation.
    if (key->prog->point_writer != WRITER_SPARSE || mode != 0 ||
        !(key->attr_mask & (1u << 1)) || key->prog->vkey.attr_kind[1] != 2) return (Range){0};
    uint64_t records;
    switch ((VkFormat)key->attr_fmt[1]) {
    case VK_FORMAT_R8G8B8A8_UINT: records = 256; break;
    case VK_FORMAT_R16G16B16A16_UINT: records = 65536; break;
    case VK_FORMAT_A2B10G10R10_UINT_PACK32:
    case VK_FORMAT_A2R10G10B10_UINT_PACK32: records = 4; break;
    default: return (Range){0};
    }
    Range target = st.sbuf[0][0];
    if (!target.size || (target.addr & 3)) return (Range){0};
    return (Range){target.addr, records * 32};
}

static Range indexed_linear_write_range(const Prog *program, uint32_t index_type, int32_t base_vertex) {
    if (program->point_writer != WRITER_LINEAR || index_type > 1 || base_vertex < 0) return (Range){0};
    // The verified writer stores a 48-byte record at gl_VertexIndex * 48.
    // Both guest index types use a 16-bit Vulkan binding, including restart sentinels.
    uint64_t offset = (uint64_t)base_vertex * 48, size = 65536ull * 48;
    Range target = st.sbuf[0][0];
    if (!target.size || (target.addr & 3) || target.addr < HEAP_BASE || offset + size > UINT32_MAX ||
        target.addr - HEAP_BASE > gmem_size || offset + size > gmem_size - (target.addr - HEAP_BASE))
        return (Range){0};
    return (Range){target.addr + offset, size};
}

static Range xfb_write_range(const Prog *program, uint64_t address, uint64_t bytes,
                             uint32_t first, uint32_t count, uint32_t base_instance, uint32_t instances) {
    uint32_t stride = program->vkey.xfb_stride;
    uint64_t vertices = (uint64_t)count * instances;
    Range buffer = st.xfb_buf[0];
    if (!program->vertex_translated || !stride || !bytes || address < buffer.addr ||
        address < HEAP_BASE || ((address | stride) & 3) || (uint64_t)first + count > INT32_MAX ||
        (uint64_t)base_instance + instances > INT32_MAX || vertices > gmem_size / stride ||
        bytes != vertices * stride || address - HEAP_BASE > gmem_size ||
        bytes > gmem_size - (address - HEAP_BASE) || address - buffer.addr > buffer.size ||
        bytes > buffer.size - (address - buffer.addr)) return (Range){0};
    return (Range){address, bytes};
}

static Range xfb_native_write_range(const Prog *program) {
    const NvnShaderStage *vertex = &st.program->stages[0];
    // These two translated vertex programs store 60 bytes to cb0[17].xy
    // in addition to their separately bounded transform feedback output.
    if (!program->vertex_translated || !vertex->code_copy ||
        program->src[0] != nvn_stage_code(vertex) || program->vi->cbuf_size[0] < 0x118 ||
        !((vertex->code_hash == 0xb56011b6a5e08bfcull && vertex->const_offset == 2816) ||
          (vertex->code_hash == 0x346564b1ba991395ull && vertex->const_offset == 2560)))
        return (Range){0};
    Range target = st.sbuf[0][0];
    const uint64_t bytes = 60;
    if (target.size < bytes || (target.addr & 3) || target.addr < HEAP_BASE ||
        target.addr - HEAP_BASE > gmem_size || bytes > gmem_size - (target.addr - HEAP_BASE))
        return (Range){0};
    return (Range){target.addr, bytes};
}

static VkDescriptorSet cull_descriptors(const VkDescriptorBufferInfo buffers[5]) {
    VkDescriptorSet set = vk_alloc_set(cull_set_layout);
    VkWriteDescriptorSet writes[5];
    for (uint32_t i = 0; i < 5; i++)
        writes[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
            .dstBinding = i, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &buffers[i]};
    vkUpdateDescriptorSets(g_vk.dev, 5, writes, 0, NULL);
    return set;
}

static bool cull_eligible(const Prog *program) {
    return gpu_draw_cull && g_vk.robust2 && in_pass && !pass_is_discard && program->gpu_cull_transform_attr &&
        pass_depth && pass_samples == 1 && !g_hr.on && !st.prim_restart &&
        pass_w >= 3840 && pass_h >= 2160 && !pass_nfeedback && !nfeedback;
}

static VkDescriptorBufferInfo mdi_cull(const PipeKey *key, VkBuffer index,
                                      uint32_t index_size, const VkDrawIndexedIndirectCommand *draws, uint32_t count,
                                      CullGeometry *geometry, bool materials) {
    const Prog *pr = key->prog;
    VkDescriptorBufferInfo none = {0};
    if (!cull_eligible(pr) || count < 4 || count > CULL_BUCKET ||
        !gmem_buf || index != gmem_buf) return none;
    // The preamble precedes main. Only disjoint, proven heap inputs can move
    // ahead of the guest's earlier writes.
    Sub *submission = sub();
    if (submission->cull_jobs == CULL_JOBS_PER_SUBMIT) return none;
    uint64_t heap_size = gmem_size & ~3ull;
    if (heap_size > g_vk.props.limits.maxStorageBufferRange || heap_size > UINT32_MAX) return none;
    struct {
        uint32_t attr[4][4], args[4];
        VkDrawIndexedIndirectCommand cmds[CULL_BUCKET];
    } input;
    uint32_t base_attr = pr->gpu_cull_transform_attr;
    const uint32_t attrs[4] = {0, base_attr, base_attr + 1, base_attr + 2};
    for (uint32_t i = 0; i < 4; i++)
        if (!cull_attrib(key, attrs[i], input.attr[i], heap_size)) return none;
    // The bounds cover the full position binding. The transform must be
    // constant across the vertices in each instance.
    if (input.attr[0][3] != 12) return none;
    for (uint32_t i = 1; i < 4; i++)
        if (input.attr[i][1] && !(input.attr[i][3] & 32)) return none;
    uint64_t instances = 0, first_instance = UINT64_MAX, end_instance = 0;
    for (uint32_t i = 0; i < count; i++) {
        const VkDrawIndexedIndirectCommand *draw = &draws[i];
        if (((uint64_t)draw->firstIndex + draw->indexCount) * index_size > heap_size) return none;
        if (draw->firstInstance < first_instance) first_instance = draw->firstInstance;
        uint64_t end = (uint64_t)draw->firstInstance + draw->instanceCount;
        if (end > UINT32_MAX + 1ull) return none;
        if (end > end_instance) end_instance = end;
        instances += draw->instanceCount;
        if (instances > CULL_MAX_INSTANCES) return none;
    }
    if (cull_inputs_changed(submission, input.attr, first_instance, end_instance)) {
        gpu_draw_heap_dependencies++;
        return none;
    }
    uint64_t min_camera_bytes = ((uint64_t)pr->gpu_cull_cb3_row + 4u) * 16u;
    if (st.ubuf[0][3].size < min_camera_bytes || !cull_init()) return none;
    uint64_t align = g_vk.props.limits.minStorageBufferOffsetAlignment;
    if (align < 4) align = 4;
    if (materials && CULL_MATERIAL_OFFSET % align) return none;
    VkDescriptorBufferInfo out = cull_output(align, materials ? CULL_MATERIAL_OFFSET + CULL_MATERIAL_BYTES : CULL_BYTES);
    if (!out.buffer) return none;
    VkDescriptorBufferInfo camera = cbuf_info(0, pr->vi, 3, 0, 0, 0);
    if (camera.range < min_camera_bytes) return none;
    uint64_t matrix = camera.offset + (uint64_t)pr->gpu_cull_cb3_row * 16u;
    camera.offset = matrix & ~(align - 1);
    camera.range = matrix - camera.offset + 4 * 16;
    input.args[0] = count;
    input.args[1] = input.attr[0][1] ? 1 + (input.attr[0][2] - 12) / input.attr[0][1] : 1;
    input.args[2] = (uint32_t)((matrix - camera.offset) / 4);
    bool greater = ss.dop == VK_COMPARE_OP_GREATER || ss.dop == VK_COMPARE_OP_GREATER_OR_EQUAL;
    input.args[3] = (pr->vkey.depth_minus_one ? 1u : 0u) |
        ((greater != (ss.vp.maxDepth < ss.vp.minDepth)) ? 2u : 0u) | (materials ? 4u : 0u);
    CullMesh *mesh = cull_mesh(submission, input.attr[0], align);
    if (!mesh) return none;
    size_t bytes = offsetof(typeof(input), cmds) + count * sizeof *draws;
    memcpy(input.cmds, draws, count * sizeof *draws);
    if (gpu_draw_geometry)
        *geometry = cull_geometry(submission, key, input.cmds, count, index_size);
    uint32_t position_stream = key->attr_bind[0];
    bool resident_position = !mesh->set && (geometry->vertex_mask & (1u << position_stream));
    if (resident_position)
        input.attr[0][0] = (uint32_t)geometry->vertex[position_stream] + key->attr_off[0];
    VkSpan jobs = vk_transient_copy(&input, bytes, align);
    VkDescriptorBufferInfo buffers[5] = {{jobs.buf, jobs.off, bytes}, {gmem_buf, 0, heap_size}, camera, out, mesh->bounds};
    VkDescriptorSet set = cull_descriptors(buffers);
    if (resident_position) {
        // Bounds consumes only the position stream. Frustum tests still read the guest instance bindings.
        buffers[1] = (VkDescriptorBufferInfo){submission->geometry, 0, CULL_GEOMETRY_BYTES};
        mesh->set = cull_descriptors(buffers);
    } else if (!mesh->set) {
        mesh->set = set;
    }

    submission->cull[submission->cull_jobs++] = (CullJob){set, count};
    gpu_draw_groups++;
    return out;
}

static void draw_culled_bucket(VkCommandBuffer cb, VkDescriptorBufferInfo commands, uint32_t offset, uint32_t capacity) {
    if (g_vk.draw_indirect_count) {
        vkCmdDrawIndexedIndirectCount(cb, commands.buffer, commands.offset + offset,
            commands.buffer, commands.offset + CULL_COUNT_OFFSET, capacity, sizeof(VkDrawIndexedIndirectCommand));
    } else {
        vkCmdDrawIndexedIndirect(cb, commands.buffer, commands.offset + offset, capacity, sizeof(VkDrawIndexedIndirectCommand));
    }
}

static bool prepare_depth_pipeline(Pipe *pipe) {
    if (!pipe->depth_pipe_tried) {
        pipe->depth_pipe_tried = true;
        if (pipeline_whole_mode(&pipe->k, 0, true, &pipe->depth_pipe) != VK_SUCCESS)
            pipe->depth_pipe = VK_NULL_HANDLE;
    }
    return pipe->depth_pipe != VK_NULL_HANDLE;
}

static bool bind_depth_pipeline(VkCommandBuffer cb, Pipe *pipe) {
    if (!prepare_depth_pipeline(pipe)) return false;
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe->depth_pipe);
    return true;
}

static bool guest_depth_eligible(const Pipe *pipe, const Prog *pr) {
    if (pass_w < 3840 || pass_h < 2160 || !pass_depth || !ss.dt || !ss.dw ||
        pipe->k.a2c || pr->fi->uses_discard || pr->fi->writes_depth || pr->fi->uses_gmem_store ||
        pr->fkey.alpha_func || pr->has_images || nfeedback || draw_feedback_mask || st.raster_discard)
        return false;
    for (uint32_t i = 0; i < pipe->k.ncolor; i++)
        if (ss.wmask[i]) return false;
    return true;
}

static bool guest_depth_only(VkCommandBuffer cb, Pipe *pipe, const Prog *pr, bool shared) {
    if ((!depth_prepass && !shared) || !guest_depth_eligible(pipe, pr) || !bind_depth_pipeline(cb, pipe)) return false;
    guest_depth_draws++;
    return true;
}

static bool mdi_depth_program(Pipe *pipe, const Prog *first, NvnProgram *candidate) {
    if (!gpu_draw_shared_depth) return false;
    static int altered_fragments = -1;
    if (altered_fragments < 0)
        altered_fragments = getenv("XCDE_SKIP_PROG") || getenv("LARECOMP_SKIP_FSHASH") ||
            getenv("XCDE_NO_STENCIL_FS") || hunt_on();
    if (!candidate || (candidate->stage_mask & ~3u) || (st.program->stage_mask & ~3u) ||
        !mdi_same_stage(&st.program->stages[0], &candidate->stages[0]) ||
        first->fi->ntex || !first->fragment_translated ||
        !guest_depth_eligible(pipe, first) || pipe->k.ncolor || altered_fragments ||
        g_settings.dof_off || tmp_enabled()) return false;
    const Prog *other = get_program_(candidate, &first->vkey, &first->fkey, true);
    return other && atomic_load(&other->state) == 1 && other->fragment_translated &&
        !other->fi->ntex && !other->fi->uses_gmem && guest_depth_eligible(pipe, other) &&
        prepare_depth_pipeline(pipe);
}

static bool mdi_depth_begin(VkCommandBuffer cb, Pipe *pipe, uint32_t count, bool materials) {
    if (!depth_prepass || count < 4 || pass_w < 3840 || pass_h < 2160 ||
        !opaque_depth_bucket(pipe->k.prog, &pipe->k)) return false;
    const Prog *pr = pipe->k.prog;
    bool alpha_test = pr->fi->uses_discard || (pr->fkey.alpha_func > 0 && pr->fkey.alpha_func < 8);
    if (materials && alpha_test) return false;
    if (!alpha_test && !bind_depth_pipeline(cb, pipe)) return false;
    const VkColorComponentFlags no_color[8] = {0};
    vkCmdSetColorWriteMaskEXT(cb, 0, ss.wmask_n, no_color);
    return true;
}

static void mdi_depth_color(VkCommandBuffer cb, const Pipe *pipe, bool materials) {
    const VkPipelineStageFlags2 tests = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                                        VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
    VkMemoryBarrier2 barrier = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = tests, .srcAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
        .dstStageMask = tests, .dstAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT};
    VkDependencyInfo dependency = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT,
        .memoryBarrierCount = 1, .pMemoryBarriers = &barrier};
    vkCmdPipelineBarrier2(cb, &dependency);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, materials ? pipe->material_pipe : pipe->pipe);
    vkCmdSetColorWriteMaskEXT(cb, 0, ss.wmask_n, ss.wmask);
    vkCmdSetDepthWriteEnable(cb, VK_FALSE);
    vkCmdSetDepthCompareOp(cb, VK_COMPARE_OP_EQUAL);
    depth_prepass_groups++;
}

// Record draw roles across a play session without dumping render targets.
static void ui_inventory_draw(const CmdRec *r, const Prog *pr, bool indexed, TexBackend *hud_target) {
    static bool full;
    if (full) return;
    NvnTexture *target = st.rt.ncolor ? st.rt.color[0] : NULL;
    if (!target || st.raster_discard) return;

    uint64_t caller = 0;
    if (r->size >= sizeof *r + sizeof caller) memcpy(&caller, r->extra, sizeof caller);
    unsigned route = !pass_hdr_hud ? 0 : pass_hdr_hud == vk_hdr_hud_layer(hud_target) ? 1 : 2;
    const uint64_t state[] = {
        caller, st.program->stages[0].code_hash, st.program->stages[1].code_hash,
        route, g_vk.hdr_output, indexed, r->x[0], st.rt.ncolor, target->width, target->height, target->format,
        st.color_state[0], st.blend[0][1], st.blend[0][2], st.blend[0][5],
        st.ds[0], st.ds[1], st.ds[3], st.channel_mask, current_feedback_mask, pr->fi->ntex,
    };
    uint32_t textures[64][3] = {0};
    for (int i = 0; i < pr->fi->ntex; i++) {
        NvnTexture *tex = shader_texture_object(1, &pr->fi->tex[i]);
        if (tex) {
            textures[i][0] = tex->width;
            textures[i][1] = tex->height;
            textures[i][2] = tex->format;
        }
    }
    uint64_t hash = hash_words(0xcbf29ce484222325ull, state, sizeof state);
    hash = hash_words(hash, textures, pr->fi->ntex * sizeof textures[0]);
    if (!hash) hash = 1;
    enum { INVENTORY_SLOTS = 32768 };
    static uint64_t seen[INVENTORY_SLOTS];
    static unsigned entries;
    unsigned slot = hash & (INVENTORY_SLOTS - 1);
    while (seen[slot]) {
        if (seen[slot] == hash) return;
        slot = (slot + 1) & (INVENTORY_SLOTS - 1);
    }
    seen[slot] = hash;
    if (++entries == INVENTORY_SLOTS / 2) {
        full = true;
        LOG("[ui-inventory] signature limit reached after this draw\n");
    }

    char sampled[2048] = "";
    size_t offset = 0;
    for (int i = 0; i < pr->fi->ntex; i++) {
        offset += snprintf(sampled + offset, sizeof sampled - offset, "%s%ux%u/%x",
                           i ? "," : "", textures[i][0], textures[i][1], textures[i][2]);
    }
    const char *routes[] = {"game-target", "hud", "additive"};
    LOG("[ui-inventory] frame=%llu caller=%llx vs=%016llx fs=%016llx fs_addr=%llx "
        "hdr=%u route=%s indexed=%u mode=%llu count=%llu instances=%llu "
        "rt0=%ux%u/%x targets=%d blend=%02x/%u/%u/%u depth=%u/%u stencil=%u "
        "mask=%x feedback=%x textures=%s\n",
        (unsigned long long)renderer_present_count(), (unsigned long long)caller,
        (unsigned long long)state[1], (unsigned long long)state[2],
        (unsigned long long)st.program->stages[1].code_addr, (unsigned)g_vk.hdr_output,
        routes[route], (unsigned)indexed, (unsigned long long)r->x[0],
        (unsigned long long)r->x[2], (unsigned long long)r->x[indexed ? 6 : 4],
        target->width, target->height, target->format, st.rt.ncolor, st.color_state[0],
        st.blend[0][1], st.blend[0][2], st.blend[0][5], st.ds[0], st.ds[1], st.ds[3],
        st.channel_mask, current_feedback_mask, sampled);
}

static void draw_(CmdRec *r, bool indexed, bool save_thumbnail) {
    cliff_batch_pending.draws = 1;  // [XCDE] T-CLIFF-BATCH
    mdi_batch_pending.draws = 1;
    if (prof) prof_tp_ = SDL_GetTicksNS();
    if (!st.program) { SKIPPED(); return; }
    if (!r->x[2] || (indexed ? !r->x[6] : !r->x[4])) return;
    bool menu_backdrop = false, menu_feedback_blur = false;
    TexBackend *menu_fade_mask = NULL;
    float menu_blur_opacity = 0.0f;
    bool menu_blur_linear_output = false;
    Prog *pr = NULL;
    Pipe *pp = NULL;
    const PipeKey *kp = NULL;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    uint32_t mode = (uint32_t)r->x[0];
    bool native = true, xfb = false, stg_writer = false;
    bool ui_box = false;
    uint64_t xfb_at = 0, xfb_bytes = 0;
    // [XCDE] Perf: fast-path repeat draw when zero non-VB state changed since the previous draw in the same pass.
    static uint64_t fast_gen, fast_pass_seq;
    static Prog *fast_pr;
    static Pipe *fast_pp;
    static uint32_t fast_mode;
    static bool fast_indexed, fast_ok;
    static int fast_on = -1;
    static bool inventory_on;
    if (__builtin_expect(fast_on < 0, 0)) {
        const char *e = getenv("XCDE_FAST_DRAW");
        fast_on = (!e || atoi(e) != 0) ? 1 : 0;  // (XCDE_NO_CHARS: skipped draws never become the fast path's program)
        e = getenv("XCDE_UI_INVENTORY");
        inventory_on = e && atoi(e) != 0;
        if (inventory_on) LOG("[ui-inventory] enabled\n");
    }
    if (__builtin_expect(fast_on && !inventory_on && fast_ok && fast_gen == g_fast_gen && in_pass && !pass_hdr_hud && !g_vk.hdr_output && !st.rt_dirty &&
                         !pass_is_discard && pass_seq_no == fast_pass_seq && indexed == fast_indexed &&
                         mode == fast_mode && ss_on && !g_debug_frame && !g_gpuprof_frame && !ck_on() &&
                         st.program->stages[1].code_hash != 0x6800de7120f4d600ull &&
                         !st.xfb_on && !st.raster_discard, 0)) {
        pr = fast_pr;
        pp = fast_pp;
        kp = &pp->k;
        cb = vk_cmd();
        if (indexed) cliff_batch_pending = cliff_batch_try(r, pr);
        if (prof) { prof_same_pipe++; prof_same_prog++; }
        goto fast_draw_vtx;
    }
    {   // [XCDE] debugging: XCDE_SKIP_PROG=<fragment code addr hex>[,...]: drop the draws of those programs
        static uint64_t skip[32];
        static int nskip = -1;
        if (nskip < 0) {
            nskip = 0;
            for (const char *p = getenv("XCDE_SKIP_PROG"); p && *p && nskip < 32;) {
                skip[nskip++] = strtoull(p, (char **)&p, 16);
                if (*p == ',') p++; else break;
            }
        }
        for (int i = 0; i < nskip; i++) if (st.program->stages[1].code_addr == skip[i]) return;
        // XCDE_ONLY_VS=<vs code addr hex>[,...]: in the debug frame, G-buffer draws (4+ colour targets) of other
        // programs are dropped - the pass image shows that geometry alone
        static uint64_t only[16];
        static int nonly = -1;
        if (nonly < 0) {
            nonly = 0;
            for (const char *p = getenv("XCDE_ONLY_VS"); p && *p && nonly < 16;) { only[nonly++] = strtoull(p, (char **)&p, 16); if (*p == ',') p++; else break; }
        }
        if (nonly && g_debug_frame && st.rt.ncolor >= 4) {
            bool keep = false;
            for (int i = 0; i < nonly; i++) keep |= st.program->stages[0].code_addr == only[i];
            if (!keep) return;
        }
    }
    { static int no_ss = -1; if (no_ss < 0) no_ss = getenv("XCDE_NO_SS") != NULL; if (no_ss) ss_forget(); }  // [XCDE] debugging: no dynamic-state caching
    { uint32_t m = (uint32_t)r->x[0]; g_draw_gs_in = m == 0 ? 1 : (m <= 3 || m == 0xa || m == 0xb) ? 2 : 3; }  // [XCDE] NVN draw mode -> GS input
    static struct {
        NvnProgram *np;
        Prog *pr;
        ShaderKey vkey, fkey;
        uint32_t skey_gen, prog_gen;
        uint8_t gs_in, mask;
        uint64_t c0, c1, h0, h1;
    } lpr_cache[16];
    ShaderKey vkey, fkey;
    const ShaderKey *p_vkey, *p_fkey;
    bool pr_ok = false;
    uint32_t lpr_slot = (uint32_t)((((uintptr_t)st.program >> 4) ^ st.skey_gen ^ g_draw_gs_in) & 15u);
    typeof(lpr_cache[0]) *lpe = &lpr_cache[lpr_slot];
    if (!st.xfb_on && lpe->pr && st.program == lpe->np && st.skey_gen == lpe->skey_gen && g_draw_gs_in == lpe->gs_in &&
        prog_tab_gen == lpe->prog_gen && st.program->stage_mask == lpe->mask &&
        st.program->stages[0].code_addr == lpe->c0 && st.program->stages[1].code_addr == lpe->c1 &&
        st.program->stages[0].code_hash == lpe->h0 && st.program->stages[1].code_hash == lpe->h1 &&
        atomic_load(&lpe->pr->state) == 1) {
        pr = lpe->pr;
        p_vkey = &lpe->vkey;
        p_fkey = &lpe->fkey;
        pr_ok = true;
    } else {
        memset(&vkey, 0, sizeof vkey);
        memset(&fkey, 0, sizeof fkey);
        p_vkey = &vkey;
        p_fkey = &fkey;
        vkey.glsl = fkey.glsl = 1;
        vkey.flip_y = fkey.flip_y = nvn_window_origin() == 0;
        vkey.depth_minus_one = nvn_depth_mode() == 0;
        for (int i = 0; i < st.nattrib; i++) vkey.attr_kind[i] = (uint8_t)attr_kind(st.attrib[i] & 0xFF);
        for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) fkey.rt_kind[i] = (uint8_t)rt_kind(st.rt.color[i]->format);
        vkey.tex_uint = stencil_unit_mask(0);  // [XCDE]
        fkey.tex_uint = stencil_unit_mask(1);
        if (st.color_state[2] && st.color_state[2] < 8 && alpha_test_on()) {  // [XCDE] T191: alpha test (a shader variant)
            fkey.alpha_func = st.color_state[2];
            fkey.alpha_ref = f32_to_f16(st.alpha_ref);
        }
        // [XCDE] T134: transform feedback (the game's grass and cloth "writer" draws): a vertex shader variant that stores
        // its captured outputs to the buffer. Capture order is exact for non-indexed lists (the game's point draws).
        if (st.xfb_on && st.xfb_buf[0].addr >= HEAP_BASE && !(st.program->stage_mask & 4)) {
            uint32_t m = (uint32_t)r->x[0];
            if (indexed || (m != 0 && m != 1 && m != 4)) {
                static int warned;
                if (!warned++) LOG("[xfb] capture of an %s draw, mode %u: not emulated\n", indexed ? "indexed" : "array", m);
            } else {
                xfb = xfb_key(&vkey);
            }
        }
        // [XCDE] Issue #261: keep UI/HUD/swapchain, fullscreen post-process quads, XFB/storage-writer draws,
        // and depth-EQUAL prepass-matched color draws (e.g. grass/foliage after a depth prepass, which otherwise
        // leave black silhouettes until the shader finishes compiling) synchronous.
        bool prepass_color = st.rt.ncolor > 0 && st.rt.depth && st.ds[0] && !st.ds[1] && st.ds[2] == 3;
        bool critical_prog = (st.rt.ncolor && st.rt.color[0] && renderer_texture_presented(st.rt.color[0])) ||
                             xfb != 0 || st.raster_discard || prepass_color;
        if (!critical_prog && st.rt.ncolor && st.rt.color[0]) {
            uint32_t d_inst = (uint32_t)(indexed ? r->x[6] : r->x[4]);
            if (d_inst <= 1 && r->x[2] <= 6 && st.viewport[0][0] == 0 && st.viewport[0][1] == 0 &&
                st.viewport[0][2] >= st.rt.color[0]->width && st.viewport[0][3] >= st.rt.color[0]->height)
                critical_prog = true;
        }
        pr = get_program(st.program, &vkey, &fkey);
        uint64_t prog_budget = critical_prog ? 0 : pipe_wait_budget_ns();
        pr_ok = pr && (prog_budget ? wait_ready_budget(&pr->state, prog_budget) : wait_ready(&pr->state, pr));
        if (pr && g_last_wait_ns > build_wait_min()) build_wait_log(pr, NULL, g_last_wait_ns);
        if (pr_ok && !xfb) {
            lpe->np = st.program; lpe->pr = pr; lpe->vkey = vkey; lpe->fkey = fkey;
            lpe->skey_gen = st.skey_gen; lpe->prog_gen = prog_tab_gen;
            lpe->gs_in = g_draw_gs_in; lpe->mask = st.program->stage_mask;
            lpe->c0 = st.program->stages[0].code_addr; lpe->c1 = st.program->stages[1].code_addr;
            lpe->h0 = st.program->stages[0].code_hash; lpe->h1 = st.program->stages[1].code_hash;
        }
    }
    if (!pr_ok) {
        static int nlog_;
        if ((nlog_++ & 255) == 0) LOG("[vk] program not ready: %s state %d fs %llx vs %llx""%c", pr ? "present" : "NULL", pr ? (int)atomic_load(&pr->state) : -1,
                              (unsigned long long)st.program->stages[1].code_addr, (unsigned long long)st.program->stages[0].code_addr, 10);
        if (oq_counting) oq_skipped = true;
        SKIPPED(); return;
    }
    if (__builtin_expect(nochars_on(), 0) && nochars_skip(pr, r)) { SKIPPED(); return; }
    if (pr->point_writer != WRITER_UNKNOWN && gw_on() && gw_draw(pr, r, indexed, mode)) { stat_draws++; return; }  // (T-SKIN-HOIST)
    if (__builtin_expect(pr->cpu_writer != NULL, 0)) {  // (T-CPU-WRITERS)
        uint64_t t0 = plat_now_ns();
        bool done = cw_draw(pr, r, indexed, mode);
        cw_ns_total += plat_now_ns() - t0;
        if (done) { stat_draws++; return; }
    }
    if (pr->vi->uses_gmem_store && !(st.xfb_on && pr->vi->xfb_only_store))
        gw_note_gpu_store_stage_slots(0, pr->point_writer != WRITER_UNKNOWN ? 1 : 16);  // (T-SKIN-HOIST: what hoisted writers must not read)
    if (pr->fi->uses_gmem_store) gw_note_gpu_store_stage(1);
    if (pr->gi && pr->gi->uses_gmem_store) gw_note_gpu_store_stage(2);
    if (st.xfb_on && st.xfb_buf[0].addr && st.xfb_buf[0].size)
        gw_note_gpu_store_range(st.xfb_buf[0].addr, st.xfb_buf[0].addr + st.xfb_buf[0].size);
    gw_note_main_reads(pr);  // (T-MORPH-HOIST)
    // [XCDE] T186: the Link's Awakening recomp's per-draw hooks (mirror mode, pot / bottle / heart tints, the pets
    // item cursor, widescreen backdrop detection) ran here on every draw; XCDE has none of them. The fragment
    // program hash is computed only for the debug switches that use it.
    static int fsh = -1;
    if (fsh < 0) fsh = getenv("LARECOMP_SKIP_FSHASH") || getenv("LARECOMP_LOG_FSHASH") || getenv("XCDE_WATCH_FS") || ct_on() || hunt_on() || getenv("XCDE_DUMP_FS_HASH") || getenv("XCDE_BLUE_FIX") || getenv("XCDE_DUMP_HDR_RAW");
    if (fsh || g_settings.dof_off) {  // (depth of field: the F1 menu turns it off and on while playing)
        static uint64_t last_fs, last_hash;
        uint64_t fs = st.program->stages[1].code_addr;
        if (fs != last_fs) {
            last_fs = fs;
            last_hash = fs ? hmix(1469598103934665603ull, (const void *)(uintptr_t)(fs + 0x30), 0x200) : 0;
        }
        if (g_nskipfs < 0) {
            g_nskipfs = 0;
            for (const char *p = getenv("LARECOMP_SKIP_FSHASH"); p && *p && g_nskipfs < 64;) {
                g_skipfs[g_nskipfs++] = strtoull(p, (char **)&p, 16);
                while (*p == ',') p++;
            }
            hunt_load_file();
        }
        for (int i = 0; i < g_nskipfs; i++) if (last_hash == g_skipfs[i]) { SKIPPED(); return; }
        if (hunt_on() && hunt_draw(last_hash)) { SKIPPED(); return; }
        // [XCDE] T183: launcher "depth of field" off (xcde.ini depth_of_field = 0). The game's DOF is a bokeh chain after
        // the lighting: CoC + half-res colour (fs 69b277b005fbc48a), 64x36 tiles, one point sprite per tile splatted into
        // a 640x360 buffer (f818597443f5fa73), then the sprites composited over the scene (8cb02bca8ec7e152). Without
        // the splat and the composite the scene stays as lit; the setup / tile passes feed nothing else.
        if (g_settings.dof_off && (last_hash == 0xf818597443f5fa73ull || last_hash == 0x8cb02bca8ec7e152ull)) { SKIPPED(); return; }
        if (g_debug_frame && getenv("LARECOMP_LOG_FSHASH")) LOG("[fshash] fs=%llx hash %016llx\n", (unsigned long long)fs, (unsigned long long)last_hash);
        g_cur_fs_hash = last_hash;
    }
    static const char *watch_fs = (const char *)1;  // ([XCDE] perf: was a getenv per draw)
    if (watch_fs == (const char *)1) watch_fs = getenv("XCDE_WATCH_FS");
    if (watch_fs && g_cur_fs_hash == strtoull(watch_fs, NULL, 16) && st.rt.depth && st.rt.depth->backend)
        g_watch_img = ((TexBackend *)st.rt.depth->backend)->image;
    // Follow the prefilter's output through the bloom-only blur and reduction
    // draws. The combine pass writes back into the already tagged first level.
    if ((pr->bloom_seed || pr->bloom_pyramid) && vk_bloom_half_res() &&
        st.rt.ncolor == 1 && !st.rt.depth && st.rt.color[0]) {
        NvnTexture *dst = st.rt.color[0];
        TexBackend *backend = dst->backend;
        if ((!backend || !backend->bloom_target) && dst->target == 1 &&
            dst->format == 0x3f && dst->samples <= 1 && dst->levels == 1 &&
            dst->width <= 320 && dst->height <= 180) {
            NvnTexture *src = pr->fi->ntex ? shader_texture_object(1, &pr->fi->tex[0]) : NULL;
            TexBackend *input = src ? src->backend : NULL;
            if (pr->bloom_seed || (input && input->bloom_target)) {
                vk_end_pass();
                st.rt_dirty = true;
                vk_tag_bloom_target(dst);
            }
        }
    }
    hdr_raw_arm_draw(pr);
    if (g_debug_frame) debug_draw(pr, r, indexed);
    if (ct_on()) ct_draw(pr, "draw");
    alias_draw_check();
    if (pr->has_images) {   // [XCDE] T192: a texture used through SULD / SUST without storage usage yet gets it (re-created, contents copied)
        ShaderInfo *sis[3] = {pr->vi, pr->fi, pr->gi};
        for (int s = 0; s < 3; s++)
            for (int i = 0; sis[s] && i < sis[s]->ntex; i++) {
                if (!sis[s]->tex[i].is_image) continue;
                NvnTexture *t = shader_texture_object(s == 2 ? 2 : s, &sis[s]->tex[i]);
                if (t && naliases) t = alias_read(t);
                if (t && sis[s]->tex[i].image_atomic) {  // [XCDE] T226: SUATOM images are declared r32ui
                    static int told;
                    if (told < 4) { told++; LOG("[vk] SUATOM image: nvn fmt %#x %ux%u (stage %d)\n", t->format, t->width, t->height, s); }
                }
                if (!t || (t->backend && (((TexBackend *)t->backend)->has_storage || ((TexBackend *)t->backend)->storage_failed))) continue;
                vk_end_pass(); st.rt_dirty = true;
                vk_tex_add_storage(t, vk_cmd());
            }
    }
    // [XCDE] Perf: when consecutive draws in the same open pass use the exact same program and bound textures
    // (e.g. UBO/transform-only changes between material-sorted meshes), skip resolve_feedback() and the per-draw
    // texture hazard/layout scan completely.
    static Prog *tex_scan_pr;
    static uint64_t tex_scan_g0, tex_scan_g1, tex_scan_pseq;
    static bool tex_scan_ok;
    bool skip_tex_scan = in_pass && !st.rt_dirty && !st.xfb_on && !pr->gi && !pr->has_images && !naliases && !snap_ok_mask &&
                         !nfeedback && !draw_feedback_mask && tex_scan_ok && tex_scan_pr == pr &&
                         tex_scan_g0 == g_stage_tex_gen[0] && tex_scan_g1 == g_stage_tex_gen[1] &&
                         tex_scan_pseq == pass_seq_no &&
                         !(tmp_enabled() && tmp_scene_frame == renderer_present_count() && !tmp_hud_started());
    NvnTexture *fb_stage_tex[128];
    bool fb_tex_ready = false;
    if (!skip_tex_scan) {
        fb_tex_ready = resolve_feedback(pr, fb_stage_tex);
        if (__builtin_expect(snap_ok_mask != 0, 0)) {
            snap_reason = "draw-depthwrite";
            if (st.rt.depth && st.ds[0] && st.ds[1]) snapshots_invalidate(st.rt.depth);
            snap_reason = "draw-colorwrite";
            for (int i = 0; i < st.rt.ncolor; i++)
                if (st.rt.color[i] && ((pr->fi->out_mask >> (i * 4)) & 0xF) &&  // [XCDE] #7: targets this shader writes
                    ((st.channel_mask >> (i * 4)) & 0xF)) snapshots_invalidate(st.rt.color[i]);
        }
    }
    // [XCDE] T136: a draw that writes memory (transform feedback capture, shader stores) starts a new pass, i.e. a full
    // barrier *before* it too (one after it was already there). The game refills one grass scratch buffer from offset
    // 0 per batch, right after the previous batch's draws read it as instance data: Maxwell runs draws in order, Vulkan
    // overlaps them inside a pass, so the new capture overwrote data still being read - a grass tuft drawn with another
    // batch's positions missed its depth prepass and showed black for a frame (user report; timing dependent).
    VkPipelineStageFlags2 wst = 0;  // [XCDE] T162 part 2: the stages of this draw that write guest memory
    if (xfb || pr->vi->uses_gmem_store) wst |= VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT;
    if (pr->fi->uses_gmem_store) wst |= VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    if (pr->gi && pr->gi->uses_gmem_store) wst |= VK_PIPELINE_STAGE_2_GEOMETRY_SHADER_BIT;
    if (__builtin_expect(cw_novr != 0 || cw_npend != 0 || (wst != 0 && cw_ndone != 0), 0) &&
        (pr->vi->uses_gmem || pr->fi->uses_gmem || (pr->gi && pr->gi->uses_gmem)))
        cw_gpu_access(pr, xfb);  // (T-CPU-WRITERS)
    if (__builtin_expect(xfb && cw_novr != 0, 0) && st.program->stages[0].control) {  // [XCDE] #337 (before the pass)
        const uint8_t *ctl = st.program->stages[0].control;
        uint64_t stride = *(const uint32_t *)(ctl + 0x6dc), inst = r->x[4] ? r->x[4] : 1;
        uint64_t at = st.xfb_buf[0].addr + st.xfb_written, end = st.xfb_buf[0].addr + st.xfb_buf[0].size;
        uint64_t hi = at + (uint64_t)(uint32_t)r->x[2] * inst * stride;
        if (at < end) gw_spill_overlapping(at, hi < end ? hi : end, true);
    }
    // [XCDE] T-STG-WRITERS: a draw whose only memory writes are vertex-shader stores (no transform-feedback emulation,
    // no fragment/geometry stores) follows NVN's contract: shader stores are unordered against later draws unless the
    // game calls nvnCommandBufferBarrier, and the game does (0x1 before a mesh's skinning writers, 0x21 after). A census
    // of the opening battle found such writers never load global memory and consecutive ones write disjoint buffers,
    // so back-to-back writers share a pass with no barrier between them. T136's rule stays for transform feedback
    // (ordered in hardware on Maxwell, so the game issues no barrier there), for any non-writer draw that follows (it
    // restarts behind the barrier as before), and for writers whose storage buffers a T197 store mirror covers or wants.
    // XCDE_STG_WRITER_PASS=0: the previous behaviour (a pass break and barrier around every writer).
    static int stg_on = -1;
    if (stg_on < 0) { const char *e = getenv("XCDE_STG_WRITER_PASS"); stg_on = !(e && atoi(e) == 0); }
    static bool stg_tail;        // the previous draw was such a writer and left its pass open
    static uint64_t stg_tail_seq;
    static Range stg_wr_ranges[64];
    static int stg_n_wr;
    // [XCDE] Phase 0: keep the four bail-out reasons apart in the trace instead of one generic "no follow".
    bool stg_vs_store = !xfb && wst == VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT;
    bool stg_xsh = stg_vs_store && xsh_stage_relevant(0);
    bool stg_defer = stg_xsh && xsh_defer_ok(pr, 0);  // [XCDE] Phase 2B: refresh the mirror when the writer pass ends
    if (stg_defer) stg_xsh = false;
    const char *stg_reason = NULL;
    stg_writer = stg_on && stg_vs_store && !stg_xsh;
    int stg_cur_n = 0;
    if (stg_writer) {
        for (int i = 0; i < 16; i++) if (st.sbuf[0][i].addr && st.sbuf[0][i].size) stg_cur_n++;
        if (!stg_cur_n) { stg_writer = false; stg_reason = "no bound storage buffer"; }  // unknown write target: keep barrier
    } else if (!stg_on) {
        stg_reason = "XCDE_STG_WRITER_PASS=0";
    } else if (stg_xsh) {
        stg_reason = "mirror relevant (xsh_stage_relevant)";
    } else if (xfb) {
        stg_reason = "transform feedback";
    } else if (stg_vs_store) {
        stg_reason = "writer not enabled";
    } else {
        stg_reason = "not a vertex-only store";
    }
    bool stg_follow = stg_tail && in_pass && !st.rt_dirty && stg_tail_seq == pass_seq_no;
    if (stg_writer && !stg_follow) {
        stg_reason = !stg_tail ? "no open writer pass"
                    : !in_pass ? "not in pass"
                    : st.rt_dirty ? "rt_dirty"
                    : "pass_seq changed";
    }
    if (stg_writer && stg_follow) {
        if (stg_n_wr + stg_cur_n > 64) { stg_follow = false; stg_reason = "stg_n_wr >= 64"; }
        for (int i = 0; stg_follow && i < 16; i++) {
            uint64_t a = st.sbuf[0][i].addr, sz = st.sbuf[0][i].size;
            if (!a || !sz) continue;
            for (int k = 0; k < stg_n_wr; k++)
                if (stg_wr_ranges[k].addr < a + sz && a < stg_wr_ranges[k].addr + stg_wr_ranges[k].size) {
                    stg_follow = false;
                    stg_reason = "writer ranges overlap";
                    break;
                }
        }
    }
    if (stg_trace_on() && stg_trace_room() && (stg_vs_store || stg_writer)) {
        LOG("[stg] f%llu vs %llx fs %llx count %llu first %lld mode %llu inst %llu pw %d: %s",
            (unsigned long long)renderer_present_count(),
            (unsigned long long)st.program->stages[0].code_addr, (unsigned long long)g_cur_fs_hash,
            (unsigned long long)r->x[2], indexed ? -1ll : (long long)r->x[1], (unsigned long long)r->x[0],
            (unsigned long long)(indexed ? r->x[6] : r->x[4]), (int)pr->point_writer,
            stg_writer && stg_follow ? "merged into open writer pass" : stg_reason);
        for (int i = 0; i < 16; i++)
            if (st.sbuf[0][i].addr && st.sbuf[0][i].size)
                LOG(" s%d=%llx+%llu", i, (unsigned long long)st.sbuf[0][i].addr, (unsigned long long)st.sbuf[0][i].size);
        LOG(" | tail %d in_pass %d rt_dirty %d seq %llu/%llu nwr %d\n", stg_tail, in_pass, st.rt_dirty,
            (unsigned long long)stg_tail_seq, (unsigned long long)pass_seq_no, stg_n_wr);
    }
    stg_tail = false;
    if (stg_writer) {
        if (!stg_follow) stg_n_wr = 0;
        for (int i = 0; i < 16 && stg_n_wr < 64; i++)
            if (st.sbuf[0][i].addr && st.sbuf[0][i].size) stg_wr_ranges[stg_n_wr++] = st.sbuf[0][i];
    } else {
        stg_n_wr = 0;
    }
    if (wst) {
        if (in_pass && !(stg_writer && stg_follow)) st.rt_dirty = true;
        pre_wr |= wst;  // (the barrier before it: earlier reads of guest memory first, T136)
    } else if (stg_follow) {
        st.rt_dirty = true;  // (a draw after the open writer pass: behind a barrier, as before)
    }
    static int simg_full = -1;  // XCDE_SIMG_FULL=1: storage images untracked (full barriers around their passes, as before)
    if (simg_full < 0) simg_full = getenv("XCDE_SIMG_FULL") != NULL;
    bool simg = simg_full && pr->has_images;
    if (simg) pass_dirty = true;
    // [XCDE] Wave 16: fuse the 4 separate s=0..2 x i=0..ntex passes (hazard, tmp_scene,
    // optimal-layout transitions, r_epoch/w_epoch) into one compact pass over active textures.
    TexBackend *draw_tb[64];
    uint8_t draw_is_img[64];
    NvnTexture *draw_ntex[64];
    int n_draw_tb = 0, n_draw_ntex = 0;
    bool hdr_map_tile = false, hdr_warning_stripes = false, hdr_panel_fill = false;
    bool hdr_options_slider_fill = false;
    bool hdr_save_thumbnail = false;
    draw_hdr_portrait = false;
    draw_hdr_menu_blur = 0;
    draw_hdr_save_thumbnail = false;
    if (save_thumbnail && g_vk.hdr_output && pr->fs_code_hash == 0x67f9fe4b5f734db1ull && pr->fi->ntex == 1) {
        NvnTexture *source = shader_texture_object(1, &pr->fi->tex[0]);
        source = source ? alias_read(source) : NULL;
        draw_hdr_save_thumbnail = source && vk_hdr_scene_is_pq(source->backend);
    }
    draw_hdr_vision_white = false;
    draw_hdr_menu_scene = NULL;
    if (!g_vk.hdr_output && skip_tex_scan && in_pass && !st.rt_dirty && !simg) {
        // Same pass, same program, same bound textures, no feedback/hazards: skip texture scan & begin_pass().
    } else {
        static int pass_draws;
        static uint64_t last_pass_seq;
        const uint64_t fr_ = renderer_present_count();
        const bool cont = in_pass && !st.rt_dirty;
        const bool opt_lay = vk_optimal_layouts_on();
        const bool check_tmp = tmp_enabled() && tmp_scene_frame == fr_ && !tmp_hud_started();
        bool reads_tmp_scene = false;
        pass_att_sampled_mask = 0;
        pass_depth_sampled = false;
        TexBackend *need_ro[64];
        VkImageLayout ro_ls[64];
        uint32_t n_ro = 0;

        ShaderInfo *sis[3] = {pr->vi, pr->fi, pr->gi};
        int fb_pos = 0;
        for (int s = 0; s < 3; s++) {
            ShaderInfo *si = sis[s];
            if (!si) continue;
            int ntex = si->ntex < 64 ? si->ntex : 64;
            for (int i = 0; i < ntex; i++) {
                NvnTexture *t = (fb_tex_ready && s < 2) ? fb_stage_tex[fb_pos++] : shader_texture_object(s, &si->tex[i]);
                if (!t) continue;
                if (s < 2 && !cont && n_draw_ntex < 64) draw_ntex[n_draw_ntex++] = t;
                TexBackend *b = (TexBackend *)t->backend;
                bool is_img = si->tex[i].is_image != 0;
                // [XCDE] Perf: static read-only material textures already in SHADER_READ_ONLY_OPTIMAL never need
                // layout transitions, attachment checks, or r_epoch tracking (WAR is covered if ever attached).
                if (__builtin_expect(b && !is_img && !b->gpu_owned && !b->w_epoch && !b->has_storage &&
                                     b->cur_layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL &&
                                     !naliases && !check_tmp, 1))
                    continue;
                bool ro_trans = false;
                if (opt_lay && b) {
                    NvnTexture *rt_ = naliases ? alias_read(t) : t;
                    TexBackend *tb_ = (TexBackend *)(rt_ && rt_->backend ? rt_->backend : b);
                    if (tb_ && tb_->image && !tb_->has_storage) {
                        bool is_att = false;
                        for (int k = 0; k < st.rt.ncolor && k < 8; k++)
                            if (st.rt.color[k] && st.rt.color[k]->backend == tb_) { pass_att_sampled_mask |= 1u << k; is_att = true; }
                        if (st.rt.depth && st.rt.depth->backend == tb_) { pass_depth_sampled = true; is_att = true; }
                        if (is_att) {
                            if (in_pass && tb_->cur_layout != VK_IMAGE_LAYOUT_GENERAL &&
                                tb_->cur_layout != VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT)
                                st.rt_dirty = true;
                        } else if (!is_img && tb_->cur_layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL &&
                                   !(cont && tb_->cur_layout == VK_IMAGE_LAYOUT_GENERAL)) {
                            bool dup = false;
                            for (uint32_t k = 0; k < n_ro; k++) if (need_ro[k] == tb_) { dup = true; break; }
                            bool queued = dup;
                            if (!dup && n_ro < 64) { need_ro[n_ro] = tb_; ro_ls[n_ro] = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; n_ro++; queued = true; }
                            if (queued && tb_ == b && dedup_barriers_on()) ro_trans = true;
                        }
                    }
                }
                if (b) {
                    if (n_draw_tb < 64) { draw_tb[n_draw_tb] = b; draw_is_img[n_draw_tb] = is_img; n_draw_tb++; }
                    if (!ro_trans && !pass_hazard && b->w_epoch == pass_epoch && !(cont && is_attachment(t))) {
                        pass_hazard = true;
                        if (cont) st.rt_dirty = true;
                    }
                }
                if (check_tmp && !reads_tmp_scene) {
                    NvnTexture *rt = naliases ? alias_read(t) : t;
                    TexBackend *b2 = rt ? (TexBackend *)rt->backend : NULL;
                    if (xcde_tmp_tex_carries_scene(b != NULL, b && b->presented, b ? b->tmp_scene_frame : ~0ull, fr_) ||
                        xcde_tmp_tex_carries_scene(b2 != NULL, b2 && b2->presented, b2 ? b2->tmp_scene_frame : ~0ull, fr_))
                        reads_tmp_scene = true;
                }
            }
        }
        if (xcde_tmp_should_split_before_hud_draw(in_pass, tmp_enabled(), pass_dbg_rt && pass_dbg_rt->presented,
                                                  tmp_hud_started(), pass_draws, last_pass_seq == pass_seq_no,
                                                  tmp_provenance_on(), tmp_scene_frame, tmp_presented_scene_frame,
                                                  reads_tmp_scene, fr_))
            st.rt_dirty = true;
        if (last_pass_seq != pass_seq_no || st.rt_dirty || !in_pass) pass_draws = 0;
        if (!in_pass || st.rt_dirty) {
            static int dc_on = -1;
            if (dc_on < 0) { const char *e = getenv("XCDE_DONT_CARE_LOAD"); dc_on = !(e && atoi(e) == 0); }
            uint32_t dmode = (uint32_t)r->x[0], dcount = (uint32_t)r->x[2];
            bool fs_prim = !indexed && ((dmode == 4 && (dcount == 3 || dcount == 6)) || (dmode == 5 && dcount == 4));
            if (dc_on && fs_prim && !pr->gi && !pr->fi->uses_discard && !pr->fi->uses_gmem_store && !pr->has_images &&
                !st.ds[0] && !st.ds[3] && !(st.color_state[2] && st.color_state[2] < 8 && alpha_test_on()) &&
                st.color_state[1] == 3 && !st.ms[0xC] && st.poly[2] != 0 && st.poly[2] != 1) {
                uint8_t dcm = 0;
                for (int i = 0; i < st.rt.ncolor && i < 8; i++) {
                    NvnTexture *t = st.rt.color[i];
                    if (!t) continue;
                    TexBackend *tb = (TexBackend *)t->backend;
                    if (tb && tb->presented) continue;
                    if ((st.color_state[0] >> i) & 1) continue;
                    if (((st.channel_mask >> (i * 4)) & 0xF) != 0xF) continue;
                    if (((pr->fi->out_mask >> (i * 4)) & 0xF) != 0xF) continue;
                    if (draw_feedback_mask & (1u << i)) continue;
                    uint32_t lv = st.rt.has_cview[i] && (st.rt.cview[i].setmask & 1) ? st.rt.cview[i].base_level : 0;
                    uint32_t gw = t->width >> lv; if (!gw) gw = 1;
                    uint32_t gh = t->height >> lv; if (!gh) gh = 1;
                    if (st.viewport[0][0] > 0.0f || st.viewport[0][1] > 0.0f ||
                        st.viewport[0][0] + st.viewport[0][2] < (float)gw ||
                        st.viewport[0][1] + st.viewport[0][3] < (float)gh) continue;
                    if (st.scissor[0][0] > 0 || st.scissor[0][1] > 0 ||
                        (int64_t)st.scissor[0][0] + st.scissor[0][2] < (int64_t)gw ||
                        (int64_t)st.scissor[0][1] + st.scissor[0][3] < (int64_t)gh) continue;
                    bool sampled = false;
                    for (int j = 0; j < n_draw_ntex; j++)
                        if (draw_ntex[j] == t) { sampled = true; break; }
                    if (!sampled) dcm |= (uint8_t)(1u << i);
                }
                pass_dont_care_mask = dcm;
            }
        }
        if (in_pass && pass_is_discard != (st.raster_discard && !pending_clear.color_mask && !pending_clear.depth && !pending_clear.stencil))
            st.rt_dirty = true;
        if (n_ro) {
            // [XCDE] Perf: preserve pass_untracked=false when ending an active pass purely for
            // tracked SHADER_READ_ONLY_OPTIMAL image transitions, avoiding a spurious full GPU stall in begin_pass().
            if (in_pass) { vk_end_pass(); pass_untracked = false; }
            vk_tex_transition_batch(vk_cmd(), need_ro, ro_ls, n_ro);
            if (dedup_barriers_on())
                for (uint32_t k = 0; k < n_ro; k++) need_ro[k]->w_epoch = 0;
        }
        TexBackend *hud_target = st.rt.ncolor == 1 && st.rt.color[0] ? st.rt.color[0]->backend : NULL;
        // Loading uses the ordinary HUD sprite shader, but its layers must stay
        // together on the game target when presentation converts the frame from SDR.
        bool loading_target = hud_target && loading_backdrop_frame == renderer_present_count() &&
                              loading_backdrop_image == hud_target->image;
        // Paused events use the same dimming quad as a loading screen.
        // The six-glyph pause title identifies the UI that follows it.
        if (g_vk.hdr_output && loading_target && indexed && r->x[2] == 4 && r->x[6] == 6 &&
            st.program->stages[0].code_hash == 0x1ab787fcb8842a77ull &&
            st.program->stages[1].code_hash == 0xccc3653e158b51c9ull && pr->fi->ntex == 1) {
            NvnTexture *font = shader_texture_object(1, &pr->fi->tex[0]);
            if (font && font->width == 1852 && font->height == 2196 && font->format == 1) {
                loading_backdrop_frame = UINT64_MAX;
                loading_target = false;
            }
        }
        // Modal dialogs use the same fullscreen dimmer as loading screens.
        // The first panel tile marks the return to HUD rendering.
        if (loading_target && vk_hdr_layer_ready(hud_target) &&
            indexed && r->x[0] == 4 && r->x[2] == 6 && r->x[6] == 1 &&
            (st.color_state[0] & 1) && st.blend[0][1] == 5 &&
            st.blend[0][2] == 6 && st.blend[0][5] == 1 &&
            st.program->stages[0].code_hash == 0xf39db69c7fec4b72ull &&
            st.program->stages[1].code_hash == 0xe3e86ad310e794eaull && pr->fi->ntex == 1) {
            NvnTexture *tile = shader_texture_object(1, &pr->fi->tex[0]);
            if (tile && tile->width == 16 && tile->height == 16 && tile->format == 0x44) {
                loading_backdrop_frame = UINT64_MAX;
                loading_target = false;
            }
        }
        // The autosave sprites can follow the same dimmer as the loading emblem.
        // Recognize the small bottom-left quads so they still use UI brightness.
        bool hdr_autosave = false;
        if (loading_target && vk_hdr_layer_ready(hud_target) &&
            indexed && r->x[0] == 4 && r->x[2] == 6 && r->x[6] == 1 &&
            (st.color_state[0] & 1) && st.blend[0][1] == 2 &&
            (st.blend[0][2] == 6 || st.blend[0][2] == 2) &&
            st.blend[0][5] == 1 && !st.ds[0] && !st.ds[3] &&
            st.program->stages[0].code_hash == 0x667acba11fccef3full &&
            st.program->stages[1].code_hash == 0x2f27feadc02db328ull && pr->fi->ntex == 1) {
            NvnTexture *tex = shader_texture_object(1, &pr->fi->tex[0]);
            float box[4];
            if (tex && tex->format == 0x4d && tex->width == tex->height &&
                (tex->width == 144 || tex->width == 80) &&
                ui_draw_quad_box(r, indexed, box)) {
                float cx = (box[0] + box[2]) * 0.5f;
                float cy = (box[1] + box[3]) * 0.5f;
                hdr_autosave = cx >= 0 && cx < st.rt.color[0]->width * 0.12f &&
                               cy > st.rt.color[0]->height * 0.85f &&
                               cy <= st.rt.color[0]->height;
            }
        }
        if (g_vk.hdr_output && st.rt.ncolor && st.rt.color[0] &&
            st.rt.color[0]->width == 1280 && st.rt.color[0]->height == 720 &&
            st.program->stages[0].code_hash == 0x819e5a77f05e6b53ull &&
            st.program->stages[1].code_hash == 0xabbca1f7a525f972ull)
            hdr_equipment_room_frame = fr_;
        // The menu blur spans several frames and uses two ping-pong textures.
        // Record the encoding on the sampled image so the last blur pass can
        // outlive the gameplay grade that produced its source.
        if (g_vk.hdr_output && st.rt.ncolor == 1 && st.rt.color[0] &&
            st.rt.color[0]->format == 0x29 && st.rt.color[0]->width == 640 &&
            st.rt.color[0]->height == 360 &&
            indexed && r->x[0] == 7 && r->x[2] == 4 && r->x[6] == 1 &&
            !(st.color_state[0] & 1) && pr->fi->ntex == 1) {
            NvnTexture *input = shader_texture_object(1, &pr->fi->tex[0]);
            TexBackend *source = input ? input->backend : NULL;
            uint64_t fs = st.program->stages[1].code_hash;
            if (pr->hdr_menu_blur && fs == 0x092e2f5ea49d8de9ull &&
                input && input->width == 1280 && input->height == 720 && input->format == 0x25) {
                draw_hdr_menu_scene = vk_hdr_menu_scene(source, true);
                draw_hdr_menu_scene_slot = 0;
                menu_blur_linear_output = draw_hdr_menu_scene || vk_hdr_scene_is_pq(source);
                if (menu_blur_linear_output) draw_hdr_menu_blur = 2;
                if (g_debug_frame)
                    LOG("[hdr-hud] menu blur capture: %s\n", draw_hdr_menu_scene ? "pre-HUD PQ" :
                        menu_blur_linear_output ? "guest PQ" : "guest SDR");
            } else if (source && (fs == 0x156684bfb29d8de9ull || fs == 0xc0374ddb7f9d8de9ull)) {
                menu_blur_linear_output = source->hdr_menu_blur_linear;
            }
        }
        if (hud_target && st.rt.color[0]->width == 1280 && st.rt.color[0]->height == 720 &&
            st.rt.color[0]->format == 0x25 && indexed && r->x[0] == 7 &&
            r->x[2] == 4 && r->x[6] == 1 && !(st.color_state[0] & 1) &&
            !st.ds[0] && !st.ds[3] && st.program->stages[0].code_hash == 0x667acba11fccef3full) {
            uint64_t shader = st.program->stages[1].code_hash;
            if ((shader == 0xb46dac89bce794eaull && pr->fi->ntex == 1) ||
                (shader == 0x6800de7120f4d600ull && pr->fi->ntex == 2)) {
                NvnTexture *blur = shader_texture_object(1, &pr->fi->tex[0]);
                if (blur && blur->width == 640 && blur->height == 360 && blur->format == 0x29) {
                    menu_backdrop = shader == 0xb46dac89bce794eaull;
                    if (!menu_backdrop) {
                        NvnTexture *base = shader_texture_object(1, &pr->fi->tex[1]);
                        menu_feedback_blur = base && base->backend == hud_target && base->format == 0x25;
                        if (g_vk.hdr_output && menu_feedback_blur &&
                            menu_blur_vertex_opacity(r, &menu_blur_opacity))
                            menu_fade_mask = blur->backend;
                    }
                    if (g_vk.hdr_output && pr->hdr_menu_blur && (menu_backdrop || menu_feedback_blur)) {
                        if (menu_backdrop) menu_fade_mask = blur->backend;
                        bool blur_linear = blur->backend && ((TexBackend *)blur->backend)->hdr_menu_blur_linear;
                        bool live_pq = menu_feedback_blur && vk_hdr_scene_is_pq(hud_target);
                        if (menu_feedback_blur) {
                            // A zero-weight feedback pass must keep the opaque blur
                            // already drawn to this target instead of sampling gameplay.
                            if (!menu_fade_mask || menu_blur_opacity > 0.0f ||
                                !vk_hdr_menu_has_solid_backdrop(hud_target))
                                draw_hdr_menu_scene = vk_hdr_menu_scene(hud_target, !live_pq);
                            draw_hdr_menu_scene_slot = 1;
                            live_pq |= draw_hdr_menu_scene != NULL;
                        }
                        // Until the HDR blur is ready, derive its color from the
                        // same PQ source as the sharp input. Keep the guest fade mask.
                        bool use_live_blur = menu_feedback_blur && live_pq && !blur_linear;
                        draw_hdr_menu_blur = (blur_linear ? 1 : 0) | (live_pq ? 2 : 0) |
                                             (use_live_blur ? 4 : 0);
                        if (g_debug_frame)
                            LOG("[hdr-hud] menu composite: blur %s, live %s\n",
                                blur_linear ? "linear HDR" : use_live_blur ? "live HDR" : "SDR",
                                !menu_feedback_blur ? "unused" : draw_hdr_menu_scene ? "pre-HUD PQ" :
                                live_pq ? "guest PQ" : "guest SDR");
                    }
                }
            }
        }
        bool frontend_backdrop = vk_hdr_frontend_backdrop(hud_target);
        // Vision transitions draw a premultiplied white full-screen quad on the PQ scene.
        // Match the geometry here and check the actual fade color in the fragment shader.
        if (g_settings.hdr_visions_paper_white && vk_hdr_scene_is_pq(hud_target) && !frontend_backdrop &&
            st.program->stages[0].code_hash == 0xa685500922f4ead7ull &&
            st.program->stages[1].code_hash == 0xa7e0523761a10e91ull &&
            indexed && r->x[0] == 4 && r->x[2] == 6 && r->x[6] == 1 && pr->fi->ntex == 0 &&
            (st.color_state[0] & 1) && st.blend[0][1] == 2 && st.blend[0][2] == 6 && st.blend[0][5] == 1) {
            float box[4];
            draw_hdr_vision_white = ui_draw_quad_box(r, indexed, box) &&
                ui_scale_is_full_frame(box, (float)st.rt.color[0]->width, (float)st.rt.color[0]->height);
        }
        if (g_vk.hdr_output && hud_target && (!loading_target || frontend_backdrop || hdr_autosave) &&
            !pending_clear.color_mask && !(current_feedback_mask & 1)) {
            uint64_t fs_code = st.program->stages[1].code_hash;
            uint64_t vs_code = st.program->stages[0].code_hash;
            bool hdr_menu_dimmer = false;
            // Menu panel fills share the loading fade program. Their vertices
            // cover only the panel even when the viewport covers the frame.
            if (fs_code == 0xa7e0523761a10e91ull && vs_code == 0xa685500922f4ead7ull &&
                indexed && r->x[2] == 6 && r->x[6] == 1) {
                float box[4];
                hdr_panel_fill = ui_draw_quad_box(r, indexed, box) &&
                    !ui_scale_is_full_frame(box, (float)st.rt.color[0]->width, (float)st.rt.color[0]->height);
                // The transition dimmer follows the field HUD and precedes
                // the menu widgets. Keep that order on the HUD attachment.
                hdr_menu_dimmer = frontend_backdrop && r->x[0] == 4 && pr->fi->ntex == 0 &&
                    !st.ds[0] && !st.ds[3] && st.blend[0][1] == 2 &&
                    st.blend[0][2] == 6 && st.blend[0][5] == 1;
            }
            bool hdr_area_map = false;
            bool hdr_banner_line = false;
            // Map tiles share the animated loading shader. The tile input,
            // rather than the shader alone, distinguishes the two draws.
            if (fs_code == 0x22d2d0ca8e135fe4ull && pr->fi->ntex == 2 &&
                st.program->stages[0].code_hash == 0x81502cc47d5be13eull) {
                NvnTexture *tile = shader_texture_object(1, &pr->fi->tex[0]);
                hdr_map_tile = tile && tile->width == 256 && tile->height == 256 &&
                               tile->format == 0x4d;
                NvnTexture *line_mask = shader_texture_object(1, &pr->fi->tex[1]);
                // The Area Map is drawn after the dimmer, with a generated
                // mask. Composite it alongside the rest of the menu.
                TexBackend *map_mask = line_mask ? line_mask->backend : NULL;
                hdr_area_map = (frontend_backdrop || vk_hdr_scene_is_pq(hud_target)) && indexed && r->x[0] == 7 &&
                    r->x[2] == 4 && r->x[6] == 1 && !st.ds[0] && !st.ds[3] &&
                    st.blend[0][1] == 5 && st.blend[0][2] == 6 && st.blend[0][5] == 1 &&
                    tile && tile->format == 0x4d && line_mask &&
                    ((line_mask->format == 1 &&
                      ((map_mask && map_mask->hdr_area_map_mask) ||
                       (tile->width == 1800 && tile->height == 1800 &&
                        line_mask->width == tile->width && line_mask->height == tile->height))) ||
                     (tile->width == 40 && tile->height == 40 && line_mask->width == 488 &&
                      line_mask->height == 80 && line_mask->format == 0x4d));
                hdr_banner_line = indexed && r->x[0] == 7 && r->x[2] == 4 && r->x[6] == 1 &&
                    !st.ds[0] && !st.ds[3] && st.blend[0][1] == 5 && st.blend[0][2] == 6 &&
                    st.blend[0][5] == 1 && tile && tile->width == 1024 && tile->height == 296 &&
                    tile->format == 0x4d && line_mask && line_mask->width == 1280 &&
                    line_mask->height == 8 && line_mask->format == 0x4d;
                // Options slider fills bind the same small bar texture in both slots.
                if (frontend_backdrop && tile && tile->width == 248 && tile->height == 16 &&
                    tile->format == 0x4d && indexed && r->x[2] == 4 && r->x[6] == 1 &&
                    !st.ds[0] && !st.ds[3] &&
                    st.blend[0][1] == 5 && st.blend[0][2] == 6 && st.blend[0][5] == 1)
                    hdr_options_slider_fill = tile == shader_texture_object(1, &pr->fi->tex[1]);
                // The save-slot card and its masked thumbnail must share the HUD attachment.
                if (tile && indexed && r->x[0] == 7 && r->x[2] == 4 && r->x[6] == 1 &&
                    !st.ds[0] && !st.ds[3] && st.blend[0][1] == 5 &&
                    st.blend[0][2] == 6 && st.blend[0][5] == 1 &&
                    ((tile->width == 320 && tile->height == 180 && tile->format == 0x25) ||
                     (tile->width == 208 && tile->height == 120 && tile->format == 0x4d))) {
                    NvnTexture *mask = shader_texture_object(1, &pr->fi->tex[1]);
                    hdr_save_thumbnail = mask && mask->width == 200 && mask->height == 112 &&
                                         mask->format == 0x4d;
                }
                if (frontend_backdrop && tile && tile->width == 192 &&
                    tile->height == 544 && tile->format == 0x25 && indexed &&
                    r->x[0] == 7 && r->x[2] == 4 && r->x[6] == 1 &&
                    !st.ds[0] && !st.ds[3] && st.blend[0][1] == 5 &&
                    st.blend[0][2] == 6 && st.blend[0][5] == 1) {
                    NvnTexture *mask = shader_texture_object(1, &pr->fi->tex[1]);
                    TexBackend *portrait = tile->backend;
                    draw_hdr_portrait = mask && mask->width == 192 && mask->height == 544 &&
                        mask->format == 0x4d && portrait && portrait->hdr_portrait_frame == fr_ + 1;
                }
                if (tile && tile->width == 232 && tile->height == 40 && tile->format == 0x4d) {
                    NvnTexture *mask = shader_texture_object(1, &pr->fi->tex[1]);
                    hdr_warning_stripes = mask && mask->width == 232 && mask->height == 40 &&
                                          mask->format == 0x4d;
                }
            }
            bool hdr_map_route = false;
            if (fs_code == 0x8b0e20708e135fe4ull && pr->fi->ntex == 2 &&
                st.program->stages[0].code_hash == 0x1683e251045be13eull) {
                NvnTexture *dot = shader_texture_object(1, &pr->fi->tex[0]);
                NvnTexture *mask = shader_texture_object(1, &pr->fi->tex[1]);
                // The expanded minimap draws the same dots through a larger mask.
                hdr_map_route = dot && dot->width == 16 && dot->height == 16 && dot->format == 0x4d &&
                                mask && mask->format == 0x4d && mask->width == mask->height &&
                                (mask->width == 144 || mask->width == 696);
            }
            // The camera cone is drawn after the map tiles with the sprite vertex
            // shader and a 160x160 mask. Keep it on the map's HUD attachment.
            bool hdr_map_cone = false;
            bool hdr_battle_ring = false;
            if (fs_code == 0xb46dac89bce794eaull && pr->fi->ntex == 1 &&
                st.program->stages[0].code_hash == 0x667acba11fccef3full) {
                NvnTexture *mask = shader_texture_object(1, &pr->fi->tex[0]);
                hdr_map_cone = mask && mask->width == 160 && mask->height == 160 &&
                               mask->format == 0x4d;
                // The battle timing ring is a mesh sampling a small UI mask.
                // Composite it between the outer gauge and the button sprite.
                hdr_battle_ring = mask && mask->width == 32 && mask->height == 32 &&
                                  mask->format == 0x4d && indexed && r->x[0] == 4 &&
                                  r->x[2] == 384 && r->x[6] == 1 &&
                                  st.blend[0][1] == 5 && st.blend[0][2] == 6 &&
                                  st.blend[0][5] == 1;
            }
            // Start entry can redraw the field HUD after its first backdrop
            // pass. The preserved layer supplies these widgets to the fade.
            if (frontend_backdrop && vk_hdr_field_split(hud_target) && xcde_system_menu_active() &&
                !st.ds[0] && !st.ds[3] && (st.color_state[0] & 1)) {
                bool field_widget = hdr_map_tile || hdr_map_route || hdr_map_cone;
                if (pr->fi->ntex == 2 && vs_code == 0x81502cc47d5be13eull &&
                    fs_code == 0x22d2d0ca8e135fe4ull) {
                    NvnTexture *tile = shader_texture_object(1, &pr->fi->tex[0]);
                    NvnTexture *mask = shader_texture_object(1, &pr->fi->tex[1]);
                    field_widget |= tile && tile->width == 4 && tile->height == 4 &&
                        tile->format == 0x44 && mask && mask->width == 144 &&
                        mask->height == 144 && mask->format == 0x4d;
                }
                if (pr->fi->ntex == 2 && vs_code == 0x4fc8fb32ce0e7f7eull &&
                    fs_code == 0xe306e8d82c797fe4ull) {
                    NvnTexture *atlas = shader_texture_object(1, &pr->fi->tex[0]);
                    NvnTexture *mask = shader_texture_object(1, &pr->fi->tex[1]);
                    field_widget |= atlas && atlas->width == 224 && atlas->height == 128 &&
                        atlas->format == 0x4d && mask && mask->width == 144 &&
                        mask->height == 144 && mask->format == 0x4d;
                }
                if (pr->fi->ntex == 1) {
                    NvnTexture *sprite = shader_texture_object(1, &pr->fi->tex[0]);
                    if (sprite && sprite->format == 0x4d) {
                        field_widget |= vs_code == 0x8035ea9b9af67e59ull &&
                            fs_code == 0xb46dac89bce794eaull &&
                            ((sprite->width == 672 && sprite->height == 384) ||
                             (sprite->width == 384 && sprite->height == 192) ||
                             (sprite->width == 224 && sprite->height == 128));
                        field_widget |= vs_code == 0x667acba11fccef3full &&
                            fs_code == 0x2f27feadc02db328ull &&
                            sprite->width == 56 && sprite->height == 56;
                    }
                }
                if (field_widget) {
                    if (g_debug_frame)
                        LOG("[hdr-hud] retained field HUD supplies duplicate draw %016llx/%016llx\n",
                            (unsigned long long)vs_code, (unsigned long long)fs_code);
                    return;
                }
            }
            if (frontend_backdrop && hdr_equipment_room_frame == fr_ && indexed &&
                r->x[0] == 7 && r->x[2] == 4 && r->x[6] == 1 && pr->fi->ntex == 1 &&
                !st.ds[0] && !st.ds[3] && st.blend[0][1] == 5 &&
                st.blend[0][2] == 6 && st.blend[0][5] == 1 &&
                vs_code == 0x667acba11fccef3full && fs_code == 0xb46dac89bce794eaull) {
                NvnTexture *model = shader_texture_object(1, &pr->fi->tex[0]);
                TexBackend *source = model ? model->backend : NULL;
                draw_hdr_portrait = source && source->hdr_portrait_frame == fr_ + 1;
            }
            bool hud_draw = (st.color_state[0] & 1) &&
                (hdr_map_tile || hdr_map_cone || hdr_battle_ring || hdr_map_route || hdr_warning_stripes || hdr_panel_fill ||
                 hdr_menu_dimmer || hdr_area_map || hdr_options_slider_fill || hdr_save_thumbnail ||
                 hdr_banner_line || draw_hdr_portrait ||
                 (frontend_backdrop && !st.ds[0] && !st.ds[3] &&
                  vs_code == 0x667acba11fccef3full && fs_code == 0xb46dac89bce794eaull) ||
                 (fs_code == 0xe3e86ad310e794eaull && vs_code == 0xf39db69c7fec4b72ull) ||
                 ((fs_code == 0x45ccbe0f3e1edc87ull || fs_code == 0xd2392e7d5e015705ull) &&
                  vs_code == 0xebabf577426310baull) ||
                 (fs_code == 0xccc3653e158b51c9ull && vs_code == 0x1ab787fcb8842a77ull) ||
                 fs_code == 0x2f27feadc02db328ull || fs_code == 0x8cb487e7c14cf9bbull ||
                 fs_code == 0x01d12398c94b9eefull || fs_code == 0xa273bfef2c460957ull ||
                 (fs_code == 0xe306e8d82c797fe4ull &&
                  st.program->stages[0].code_hash == 0x4fc8fb32ce0e7f7eull) ||
                 (fs_code == 0xb46dac89bce794eaull &&
                  st.program->stages[0].code_hash == 0x8035ea9b9af67e59ull) ||
                 // Archive-identified layout families can use the HUD layer
                 // when the draw uses ordinary source-alpha blending.
                 (st.blend[0][1] == 5 && st.blend[0][2] == 6 && st.blend[0][5] == 1 &&
                  !st.ds[0] && !st.ds[3] && !st.raster_discard && !pr->has_images &&
                  pr->fi->out_mask == 0xf && !pr->fi->uses_gmem_store &&
                  hdr_layout_program(vs_code, fs_code)));
            if (hud_draw && !vk_hdr_hud_layer(hud_target) && vk_hdr_layer_ready(hud_target)) {
                if (in_pass) { vk_end_pass(); st.rt_dirty = true; }
                vk_hdr_layer_begin(vk_cmd(), hud_target, false);
            }
            bool landmark_backdrop = false;
            if (vs_code == 0x81502cc47d5be13eull && fs_code == 0x2ce1fef6d2fe4bd0ull &&
                pr->fi->ntex == 3 && indexed && r->x[0] == 7 && r->x[2] == 4 &&
                r->x[6] == 1 && !(st.color_state[0] & 1)) {
                NvnTexture *panel = shader_texture_object(1, &pr->fi->tex[0]);
                NvnTexture *blur = shader_texture_object(1, &pr->fi->tex[1]);
                NvnTexture *scene = shader_texture_object(1, &pr->fi->tex[2]);
                landmark_backdrop = panel && panel->width == 344 && panel->height == 88 &&
                    panel->format == 0x4d && blur && blur->width == 8 && blur->height == 8 &&
                    blur->format == 0x29 && scene && scene->backend == hud_target;
            }
            if (!landmark_backdrop &&
                (hud_draw || (!menu_backdrop && !menu_feedback_blur && vk_hdr_tip_layer(hud_target))))
                draw_hdr_hud = vk_hdr_hud_layer(hud_target);
            // Chance and autosave glows use additive RGB without HUD coverage.
            if (draw_hdr_hud && fs_code == 0x2f27feadc02db328ull &&
                st.program->stages[0].code_hash == 0x667acba11fccef3full &&
                pr->fi->ntex == 1 && indexed && r->x[2] == 6 && r->x[6] == 1 &&
                st.blend[0][1] == 2 && st.blend[0][2] == 2 && st.blend[0][5] == 1) {
                NvnTexture *glow = shader_texture_object(1, &pr->fi->tex[0]);
                // The streak and flare use different textures in the two
                // phases of the animation, followed by the settled glow.
                if (hdr_autosave || (glow && glow->format == 0x4d &&
                    ((glow->width == 376 && (glow->height == 72 || glow->height == 24)) ||
                     ((glow->width == 160 || glow->width == 168) && glow->height == 184) ||
                     (glow->width == 120 && glow->height == 16)))) {
                    if (in_pass) { vk_end_pass(); st.rt_dirty = true; }
                    draw_hdr_hud = vk_hdr_chance_begin(vk_cmd(), hud_target);
                }
            }
        }
        if (in_pass && pass_hdr_hud != draw_hdr_hud) st.rt_dirty = true;
        // A retained feedback layout belongs to the old attachment. HUD draws
        // that do not read it can switch to the separate color attachment.
        if (draw_hdr_hud && (draw_feedback_mask & 1)) {
            if (in_pass) vk_end_pass();
            draw_feedback_mask = current_feedback_mask;
            st.rt_dirty = true;
        }
        if (g_debug_frame && hud_target && vk_hdr_layer_ready(hud_target)) {
            LOG("[hdr-hud] pass %d route %s vs %016llx fs %016llx textures %d map_tile %d "
                "feedback %#x/%#x blend %#x factors %u/%u op %u stencil %u clear %#x\n",
                debug_pass_no, !draw_hdr_hud ? "scene" :
                    draw_hdr_hud == vk_hdr_hud_layer(hud_target) ? "layer" : "additive",
                (unsigned long long)st.program->stages[0].code_hash,
                (unsigned long long)st.program->stages[1].code_hash, pr->fi->ntex, hdr_map_tile,
                current_feedback_mask, draw_feedback_mask, st.color_state[0],
                st.blend[0][1], st.blend[0][2], st.blend[0][5], st.ds[3], pending_clear.color_mask);
        }
        // Run the native PQ grade in a dedicated float attachment. Resolve a
        // compatible copy back to the guest target when this pass ends.
        draw_hdr_precise = g_vk.hdr_output && pr->hdr_lut && !draw_hdr_hud && !hdr_portrait_target() && !hdr_equipment_grade() &&
            hud_target && hud_target->format == VK_FORMAT_R8G8B8A8_UNORM &&
            hud_target->samples == 1 && hud_target->levels == 1 && hud_target->layers == 1 &&
            hud_target->base_type == VK_IMAGE_VIEW_TYPE_2D &&
            !draw_feedback_mask && !(pass_att_sampled_mask & 1) && !st.raster_discard &&
            !(st.color_state[0] & 1) && st.color_state[1] == 3 && (st.channel_mask & 0xf) == 0xf &&
            vk_hdr_precision_supported();
        if (draw_hdr_precise && in_pass) st.rt_dirty = true;
        begin_pass();
        draw_hdr_precise = false;
        if (inventory_on) ui_inventory_draw(r, pr, indexed, hud_target);
        draw_hdr_hud = NULL;
        last_pass_seq = pass_seq_no;
        pass_draws++;
        if (reads_tmp_scene) {
            if (pass_dbg_rt && pass_dbg_rt->presented) {
                tmp_presented_scene_frame = fr_;
            } else {
                for (int i = 0; i < st.rt.ncolor && i < 8; i++)
                    if (st.rt.color[i] && st.rt.color[i]->backend) {
                        TexBackend *rb = (TexBackend *)st.rt.color[i]->backend;
                        if (!rb->presented) rb->tmp_scene_frame = fr_;
                    }
            }
        }
        tex_scan_ok = in_pass && !st.rt_dirty && !nfeedback && !draw_feedback_mask && !pr->has_images && !naliases && !simg;
        if (tex_scan_ok) {
            tex_scan_pr = pr;
            tex_scan_g0 = g_stage_tex_gen[0];
            tex_scan_g1 = g_stage_tex_gen[1];
            tex_scan_pseq = pass_seq_no;
        }
    }
    // [XCDE] T162 part 2: guest memory this draw reads (vertex / index fetch, heap loads) and writes
    mem_rd |= VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT | VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT |
              (pr->vi->uses_gmem ? VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT : 0) | (pr->fi->uses_gmem ? VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT : 0) |
              (pr->gi && pr->gi->uses_gmem ? VK_PIPELINE_STAGE_2_GEOMETRY_SHADER_BIT : 0);
    mem_wr |= wst;
    if (simg) pass_dirty = true;
    for (int i = 0; i < n_draw_tb; i++) {
        draw_tb[i]->r_epoch = pass_epoch;
        if (draw_is_img[i]) draw_tb[i]->w_epoch = pass_epoch;
    }
    cb = vk_cmd();
    if (g_gpuprof_frame) {  // [XCDE] XCDE_GPUPROF_VS=<hex vs>[,...]: with LARECOMP_GPUPROF_AT, a timestamp before each draw of those programs
        static int profile_lighting = -1;
        if (profile_lighting < 0) {
            const char *e = getenv("XCDE_GPUPROF_LIGHT");
            profile_lighting = e && atoi(e) != 0;
        }
        uint64_t fragment_hash = st.program->stages[1].code_hash;
        if (profile_lighting && (fragment_hash == CLUSTERED_LIGHT_FS_HASH || fragment_hash == 0xbab8a4f8fdf6e573ull))
            gp_mark(cb, "lighting draw, fs %016llx", (unsigned long long)fragment_hash);
        static uint64_t pvs[8]; static int npvs = -1;
        if (npvs < 0) { npvs = 0; for (const char *p = getenv("XCDE_GPUPROF_VS"); p && *p && npvs < 8;) { pvs[npvs++] = strtoull(p, (char **)&p, 16); if (*p == ',') p++; else break; } }
        for (int i = 0; i < npvs; i++)
            if (st.program->stages[0].code_addr == pvs[i])
                gp_mark(cb, "  draw vs %llx inst %llu count %llu", (unsigned long long)pvs[i], (unsigned long long)(indexed ? r->x[6] : r->x[4]),
                        (unsigned long long)r->x[2]);
    }

    VkPrimitiveTopology topo;
    uint8_t cls;
    native = topology(mode, &topo, &cls);
    if (!native && mode != 6 && mode != 7 && mode != 9) { SKIPPED(); return; }

    // [XCDE] GitHub #97: the fragment textures and the wide-box classification come before the pipeline (they were
    // after the vertex set): a UI draw past the box needs the vertex variant that shrinks clip space (vkey.wide_ui).
    g_draw_wide_remap = 0;
    VkDescriptorImageInfo fii[64];
    float box_u = 1, box_ox = 0, box_oy = 0;
    uint8_t wide_ui = 0;
    float ui_s = ui_scale_factor();  // [XCDE] GitHub #121: HUD scale (1 = the game's own size)
    bool ui_s_draw = false;
    bool preview = menu_hud_preview_active();
    HudScaleGroup preview_group = HUD_SCALE_OTHER;
    float preview_box[4] = {0};
    float ui_s_ax = 0, ui_s_ay = 0;  // (this draw's anchor, guest pixels)
    static int ui_stretch = -1;
    if (__builtin_expect(ui_stretch < 0, 0)) ui_stretch = getenv("XCDE_UI_STRETCH") != NULL;
    bool ui_classify = !ui_stretch && (fabsf(pass_sx - pass_sy) > 0.01f * pass_sy || ui_s != 1.0f || g_settings.hide_hud || preview) &&
                       st.rt.ncolor && renderer_texture_presented(st.rt.color[0]);
    const uint64_t ui_frame = renderer_present_count();
    // The battle timing flare draws into the scene before the Layout HUD.
    // Both layers use the timing prompt's center anchor.
    bool scale_timing_flare = false;
    if (!ui_stretch && (ui_s != 1.0f || g_settings.hide_hud) &&
        indexed && mode == 7 && r->x[2] == 4 && r->x[6] == 1 &&
        st.program->stages[0].code_hash == 0x6471a01cb01ab300ull &&
        st.program->stages[1].code_hash == 0xe5045f7ea32dd918ull &&
        st.rt.ncolor == 1 && st.rt.color[0] && st.rt.color[0]->format == 0x3f &&
        st.viewport[0][0] == 0 && st.viewport[0][1] == 0 &&
        st.viewport[0][2] == st.rt.color[0]->width && st.viewport[0][3] == st.rt.color[0]->height &&
        (st.color_state[0] & 1) && pr->fi->ntex == 1) {
        const NvnTexture *flare = shader_texture_object(1, &pr->fi->tex[0]);
        if (flare && flare->format == 0x25 && flare->width == flare->height &&
            (flare->width == 32 || flare->width == 64)) {
            if (!preview && g_settings.hide_hud) return;
            uint32_t disabled = preview ? menu_hud_preview_disabled() : g_settings.hud_scale_disabled;
            scale_timing_flare = ui_s != 1.0f && hud_scale_group_enabled(disabled, HUD_SCALE_TIMING);
        }
    }
    // Detect title art before the presented-target and HUD-preview checks.
    // The title layout can be emitted into the intermediate HUD target.
    if (st.rt.ncolor == 1 && st.rt.color[0] &&
        st.rt.color[0]->width == 1280 && st.rt.color[0]->height == 720 &&
        indexed && mode == 4 && r->x[2] == 6 && r->x[6] == 1 &&
        st.program->stages[0].code_hash == 0x667acba11fccef3full &&
        st.program->stages[1].code_hash == 0x2f27feadc02db328ull &&
        pr->fi->ntex == 1 && (st.color_state[0] & 1)) {
        const NvnTexture *tile = shader_texture_object(1, &pr->fi->tex[0]);
        if (tile && tile->format == 0x4d &&
            ((tile->width == 600 && tile->height == 80) ||
             (tile->width == 992 && tile->height == 504))) {
            if (g_debug_frame && ui_scale_menu_frame != ui_frame)
                LOG("[ui-scale] frame %llu: title screen boundary\n", (unsigned long long)ui_frame);
            ui_scale_menu_frame = ui_frame;
        }
    }

    // The Landmark panel samples the presented color attachment to composite its backdrop.
    bool native_landmark_backdrop = st.rt.ncolor && st.rt.color[0] &&
        st.program->stages[0].code_hash == 0x81502cc47d5be13eull &&
        st.program->stages[1].code_hash == 0x2ce1fef6d2fe4bd0ull && pr->fi->ntex == 3 &&
        shader_texture_object(1, &pr->fi->tex[2]) == st.rt.color[0] &&
        renderer_texture_presented(st.rt.color[0]);
    // Bloom needs source dimensions even if reflection lists the uniform before the sampler.
    bool need_pre_fii = native_landmark_backdrop || pr->bloom_downsample || pr->bloom_prefilter || pr->bloom_tent || ui_classify || (ui_s != 1.0f && st.rt.ncolor && st.rt.color[0]);

    if (__builtin_expect(need_pre_fii, 0)) {
        uint64_t prof_tx_ = prof ? SDL_GetTicksNS() : 0;
        for (int i = 0; i < pr->fi->ntex && i < 64; i++) {
            float sc[2]; uint32_t wh[2];
            texture_info(1, pr->fi, i, &fii[i], sc, wh);
            tex_sc[1][i][0] = sc[0]; tex_sc[1][i][1] = sc[1]; tex_wh[1][i][0] = wh[0]; tex_wh[1][i][1] = wh[1]; tex_d16[1][i] = ti_d16; tex_depth[1][i] = ti_depth;
            tex_presented[1][i] = ti_presented; tex_alloc[1][i][0] = ti_alloc[0]; tex_alloc[1][i][1] = ti_alloc[1];
        }
        if (prof) prof_tex += SDL_GetTicksNS() - prof_tx_;
    }
    {
        if (__builtin_expect(ui_classify, 0)) {
        // Draws into the swapchain image (see renderer.m): composites fill the window, UI goes in a centred 16:9 box.
        // [XCDE] GitHub #24/#22 feedback: the mapping must not vary per element - every non-fullscreen draw is a UI
        // piece (the frosted panels sample the same blurred copy but stay UI pieces, as renderer.m says) and now all
        // of them use the same centred box, so their positions keep the Switch's geometry on any aspect ratio.
        bool scene_read = false;  // samples a reshaped texture the size of the framebuffer (the scene itself)
        for (int i = 0; i < pr->fi->ntex && i < 64; i++)
            if ((tex_sc[1][i][0] != 1 || tex_sc[1][i][1] != 1) && tex_wh[1][i][0] == st.rt.color[0]->width &&
                tex_wh[1][i][1] == st.rt.color[0]->height)
                scene_read = true;
        uint32_t draw_inst = (uint32_t)(indexed ? r->x[6] : r->x[4]);
        bool fullscreen_quad = draw_inst <= 1 && r->x[2] <= 6 && st.viewport[0][0] == 0 && st.viewport[0][1] == 0 &&
                               st.viewport[0][2] >= st.rt.color[0]->width && st.viewport[0][3] >= st.rt.color[0]->height;
        // Only a full-target quad is allowed to fill the window; every other draw (panels, bars, menus) keeps the box.
        // The title-screen grade is a scene composite even when its inputs are at 1x.
        // Match the fullscreen pass by program so HUD scaling cannot shrink its viewport.
        bool title_scene_grade = fullscreen_quad && pr->fi->ntex == 4 &&
            st.program->stages[0].code_hash == 0x964ede7b65a2ef30ull &&
            st.program->stages[1].code_hash == 0xdd4383c61188347eull;
        bool reads_scene = fullscreen_quad && (scene_read || title_scene_grade);
        bool fullscreen_fill = pr->fi->ntex == 0 && fullscreen_quad;
        // [XCDE] GitHub #243: untextured 2D UI quads (e.g. colored level bar fills in the Arts menu) share the full
        // 1280x720 viewport and the a685500922f4ead7 / a7e0523761a10e91 UI shader with the #183 warp/menu fade. Only
        // a quad whose transformed 2D box actually covers the guest frame is a fullscreen fill; smaller UI quads stay
        // in the centred 16:9 box so they align with their textured outlines on non-16:9 aspect ratios.
        if (fullscreen_fill) {
            float qbox[4];
            if (ui_draw_quad_box(r, indexed, qbox) &&
                !ui_scale_is_full_frame(qbox, (float)st.rt.color[0]->width, (float)st.rt.color[0]->height))
                fullscreen_fill = false;
        }
        if (fullscreen_quad && !reads_scene && pr->fi->ntex == 1 && (tex_sc[1][0][0] != 1 || tex_sc[1][0][1] != 1)) reads_scene = true;
        // [XCDE] V9: a full-target pass into the window that samples ANY scene-scaled texture is a composite of the scene
        // even when none of its textures has exactly the window texture's size (post effects that read a smaller or
        // differently sized copy of the scene). Before, such a pass was shrunk into the centred 16:9 box: black bars while
        // the effect ran (e.g. while the camera moves).
        bool v9_relaxed = false;
        if (fullscreen_quad && !reads_scene && pr->fi->ntex > 1) {
            for (int i = 0; i < pr->fi->ntex && i < 64; i++)
                if (tex_sc[1][i][0] != 1 || tex_sc[1][i][1] != 1) { reads_scene = true; v9_relaxed = true; break; }
        }
        static uint64_t wide_frame = ~0ull;
        if (reads_scene) wide_frame = renderer_present_count();
        bool fade_fill = false;
        if (fullscreen_fill && st.ubuf[1][0].addr && st.ubuf[1][0].size >= 12) {
            const float *c = (const float *)(uintptr_t)st.ubuf[1][0].addr;
            bool black = c[0] < 0.01f && c[1] < 0.01f && c[2] < 0.01f, white = c[0] > 0.99f && c[1] > 0.99f && c[2] > 0.99f;
            fade_fill = black || white;
        }
        bool composite = reads_scene || fade_fill || (fullscreen_fill && wide_frame == renderer_present_count());
        {   // [XCDE] GitHub #183: the screen fade the load screen paints over the finished picture (a 0-texture quad over the
            // whole guest target; the warp fade is the last window draw of those frames). Its colour is not in cb0 (that
            // uniform holds a mode, not a colour: the fade_fill test cannot see it). Kept in the centred 16:9 box it blacked
            // out the box only, and during a skip travel the destination field keeps rendering, so the field showed at the
            // sides of an ultrawide window while the box went black. It fills the window now, like the black/white fades.
            // Programs: the warp / menu fade (vs a685500922f4ead7, fs a7e0523761a10e91) and the boot / save-load screen
            // (fs 6a43f4c27a13b6e7). XCDE_LOAD_FADE_WIDE=0 turns it off (the box, as before).
            static int load_fade = -1;
            if (load_fade < 0) { const char *e = getenv("XCDE_LOAD_FADE_WIDE"); load_fade = !e || atoi(e) != 0; }
            if (load_fade && fullscreen_fill) {
                uint64_t vh = st.program->stages[0].code_hash, fh = st.program->stages[1].code_hash;
                if ((vh == 0xa685500922f4ead7ull && fh == 0xa7e0523761a10e91ull) || fh == 0x6a43f4c27a13b6e7ull) {
                    composite = true;
                    static int logged;
                    if (!logged++) LOG("[wide] load screen fade fills the window (#183)\n");
                }
            }
        }
        if (!composite) wide_frame = ~0ull;
        // [XCDE] GitHub #97: menus keep the 16:9 box. Their decorations are drawn a little past the Switch's screen to
        // look flush with its edge (the main menu's top-right rule, the selected item's tab) and would hang into the
        // sides. A menu is open while its blurred scene backdrop (that shader as a composite) or its frame
        // (ccc3653e158b51c9, from the first frame of the opening until the menu is gone) was drawn in the last few
        // frames; neither is drawn in the field (XCDE_WIDE_FS_TRACE, Colony 9 / main menu / load screen).
        static uint64_t menu_frame = ~0ull;
        {
            uint64_t h = st.program->stages[1].code_hash;
            if ((composite && h == 0xb46dac89bce794eaull) || (!composite && h == 0xccc3653e158b51c9ull))
                menu_frame = renderer_present_count();
            // Track the two-input menu feedback blur so Main Menu entry trim and
            // fullscreen menu transition dimmers can hand off to native menu sizing.
            if (fullscreen_quad && h == 0x6800de7120f4d600ull &&
                st.program->stages[0].code_hash == 0x667acba11fccef3full &&
                indexed && r->x[0] == 7 && r->x[2] == 4 && draw_inst == 1 &&
                !(st.color_state[0] & 1) && !st.ds[0] && !st.ds[3] && pr->fi->ntex == 2) {
                NvnTexture *blur = shader_texture_object(1, &pr->fi->tex[0]);
                NvnTexture *base = shader_texture_object(1, &pr->fi->tex[1]);
                if (blur && blur->width == 640 && blur->height == 360 && blur->format == 0x29 &&
                    base && base->backend == st.rt.color[0]->backend && base->format == 0x25)
                    ui_scale_menu_feedback_frame = renderer_present_count();
            }
            // Main Menu entry starts with these trim sprites after the feedback blur.
            // Wait for the menu draw so field widgets can still fade at their HUD scale.
            if (ui_scale_menu_feedback_frame == renderer_present_count() &&
                h == 0x2f27feadc02db328ull &&
                st.program->stages[0].code_hash == 0x667acba11fccef3full &&
                indexed && r->x[0] == 4 && r->x[2] == 6 && draw_inst == 1 &&
                (st.color_state[0] & 1) && pr->fi->ntex == 1) {
                NvnTexture *trim = shader_texture_object(1, &pr->fi->tex[0]);
                if (trim && trim->width == 368 && trim->height == 8 && trim->format == 0x4d)
                    ui_scale_menu_frame = renderer_present_count();
            }
            // Fullscreen menu transition dimmer after the feedback blur also marks
            // the handoff to native menu sizing.
            if (ui_scale_menu_feedback_frame == renderer_present_count() && fullscreen_fill &&
                h == 0xa7e0523761a10e91ull &&
                st.program->stages[0].code_hash == 0xa685500922f4ead7ull &&
                indexed && r->x[0] == 4 && r->x[2] == 6 && draw_inst == 1 &&
                (st.color_state[0] & 1) && !st.ds[0] && !st.ds[3] &&
                st.blend[0][1] == 2 && st.blend[0][2] == 6 && st.blend[0][5] == 1) {
                ui_scale_menu_frame = renderer_present_count();
            }
            // The one-input backdrop also marks the handoff from the field HUD.
            // The feedback fade can draw before the game redraws field widgets.
            if (fullscreen_quad && h == 0xb46dac89bce794eaull &&
                st.program->stages[0].code_hash == 0x667acba11fccef3full &&
                indexed && r->x[0] == 7 && r->x[2] == 4 && draw_inst == 1 &&
                !(st.color_state[0] & 1) && !st.ds[0] && !st.ds[3] && pr->fi->ntex == 1) {
                NvnTexture *blur = shader_texture_object(1, &pr->fi->tex[0]);
                if (blur && blur->width == 640 && blur->height == 360 && blur->format == 0x29)
                    ui_scale_menu_frame = renderer_present_count();
            }
        }
        bool menu_open = menu_frame != ~0ull && renderer_present_count() - menu_frame <= 4;
        // The field HUD can return as soon as the menu backdrop stops drawing.
        bool ui_menu = ui_scale_menu_frame == renderer_present_count();
        {   // [XCDE] #97 diagnostic (XCDE_WIDE_FS_TRACE=1): per frame, the window draws' fragment shaders (C composite,
            // U UI), logged when the frame's set changes - which draws exist only while a menu is open
            static int tr = -1;
            if (tr < 0) tr = getenv("XCDE_WIDE_FS_TRACE") != NULL;
            if (tr) {
                static uint64_t fr = ~0ull, cur[96], prev_sig;
                static int n;
                static char kind[96];
                uint64_t now = renderer_present_count();
                if (now != fr) {
                    uint64_t sig = 1469598103934665603ull;
                    for (int i = 0; i < n; i++) { sig ^= cur[i] + kind[i]; sig *= 0x100000001B3ull; }
                    if (n && sig != prev_sig) {
                        prev_sig = sig;
                        char line[96 * 20 + 64];
                        int o = snprintf(line, sizeof line, "[wide-fs] frame %llu:", (unsigned long long)fr);
                        for (int i = 0; i < n && o < (int)sizeof line - 20; i++)
                            o += snprintf(line + o, sizeof line - o, " %c%016llx", kind[i], (unsigned long long)cur[i]);
                        LOG("%s\n", line);
                    }
                    fr = now; n = 0;
                }
                uint64_t h = st.program->stages[1].code_hash;
                char k = composite ? 'C' : 'U';
                bool dup = false;
                for (int i = 0; i < n; i++) if (cur[i] == h && kind[i] == k) { dup = true; break; }
                if (!dup && n < 96) { cur[n] = h; kind[n] = k; n++; }
            }
        }
        g_draw_wide_remap = !composite;  // [XCDE] frost fix: non-composite draws read the 16:9 box of the window texture
        static int no_wide_log = -1;
        if (no_wide_log < 0) no_wide_log = getenv("XCDE_NO_WIDE_LOG") != NULL;
        if ((v9_relaxed || (!composite && fullscreen_quad)) && !no_wide_log) {
            // [XCDE] V9 diagnostic ("[wide-box]" in last_game.log): one line per distinct fragment shader, at most 80
            static uint64_t seen_fs[96];
            static int nseen;
            uint64_t fsh = st.program->stages[1].code_hash;
            bool known = false;
            for (int i = 0; i < nseen; i++) if (seen_fs[i] == fsh) { known = true; break; }
            if (!known && nseen < 80) {
                seen_fs[nseen++] = fsh;
                LOG("[wide-box] %s: fs %016llx ntex %d rt %ux%u vp %.0f %.0f %.0f %.0f pass %.3f %.3f tex0 sc %.3f,%.3f wh %ux%u\n",
                    v9_relaxed ? "now a composite (fills the window)" : "fullscreen quad kept in the 16:9 box",
                    (unsigned long long)fsh, (int)pr->fi->ntex, (unsigned)st.rt.color[0]->width, (unsigned)st.rt.color[0]->height,
                    (double)st.viewport[0][0], (double)st.viewport[0][1], (double)st.viewport[0][2], (double)st.viewport[0][3],
                    (double)pass_sx, (double)pass_sy, (double)tex_sc[1][0][0], (double)tex_sc[1][0][1],
                    (unsigned)tex_wh[1][0][0], (unsigned)tex_wh[1][0][1]);
            }
        }
        if (!composite) {
            int pw, ph;
            pass_size(&pw, &ph);
            float u = fminf(pass_sx, pass_sy);
            ui_box = true; box_u = u;
            box_ox = (pw - st.rt.color[0]->width * u) * 0.5f;
            box_oy = (ph - st.rt.color[0]->height * u) * 0.5f;
            // [XCDE] GitHub #97: the box viewport clipped whatever the game places past it (NPC speech bubbles, shop and
            // quest icons over people at the sides of an ultrawide view). The viewport grows to the window instead and
            // the vertex stage divides clip x (or y) by the same q (shader.h wide_ui): identical inside the box.
            // XCDE_UI_CLIP_16x9=1 keeps the old clipping.
            static int clip169 = -1;
            if (clip169 < 0) clip169 = getenv("XCDE_UI_CLIP_16x9") != NULL;
            double fx = (double)pw / (st.rt.color[0]->width * u), fy = (double)ph / (st.rt.color[0]->height * u);
            bool along_y = fy > fx;
            double f = along_y ? fy : fx;
            if (!clip169 && !menu_open && f > 1.004) {
                int n = (int)ceil((f - 1.0) * 32.0 - 1e-6);
                if (n < 1) n = 1;
                if (n <= 127) wide_ui = (uint8_t)(n | (along_y ? 0x80 : 0));
            }
            // [XCDE] #121: the HUD only - menus are whole-screen layouts and stay as the game draws them
            if ((ui_s != 1.0f || g_settings.hide_hud || preview) && !ui_menu) {
                ui_s_draw = ui_scale_element(r, indexed, pr->fi, &ui_s_ax, &ui_s_ay, &preview_group,
                                             preview ? preview_box : NULL);
                if (!ui_s_draw) preview_box[2] = preview_box[0];
                if (!preview && g_settings.hide_hud && ui_s_draw) return;
                uint32_t disabled = preview ? menu_hud_preview_disabled() : g_settings.hud_scale_disabled;
                ui_s_draw = ui_s_draw && ui_s != 1.0f && hud_scale_group_enabled(disabled, preview_group);
                // Bubble vertices can extend beyond the guest's right edge.
                // Keep the scaled geometry in the clip volume and let the
                // physical target bounds clip it.
                if (ui_s_draw && preview_group == HUD_SCALE_SPEECH && !(wide_ui & 0x80) &&
                    st.viewport[0][2] > 0) {
                    const float *vp = st.viewport[0];
                    float base_center = vp[0] + 0.5f * vp[2];
                    float center = box_ox + box_u * (ui_s * base_center + (1 - ui_s) * ui_s_ax);
                    float radius = fmaxf(center, pw - center);
                    float width = ui_s * box_u * vp[2];
                    int extra = (int)ceilf(32.0f * (2 * radius / width - 1));
                    if (extra > wide_ui) wide_ui = (uint8_t)(extra < 127 ? extra : 127);
                }

            }
            else if (ui_s != 1.0f && g_debug_frame && getenv("XCDE_UI_SCALE_LOG"))
                LOG("[ui-scale] vs %llx: menu open (not scaled)\n", (unsigned long long)st.program->stages[0].code_addr);
        }
        }  // (if !ui_stretch ...)
    }
    if (wide_ui) {  // [XCDE] #97: the draw's program with the widened clip-space epilogue (same textures and buffers)
        ShaderKey wk = *p_vkey;
        ShaderKey fk = *p_fkey;
        wk.wide_ui = wide_ui;
        Prog *wp = get_program(st.program, &wk, &fk);
        if (wp && wait_ready(&wp->state, wp)) { pr = wp; vkey = wk; p_vkey = &vkey; }
        else wide_ui = 0;  // (not built: this draw keeps the box, as before)
    }
    uint64_t prof_tk_ = prof ? SDL_GetTicksNS() : 0;
    if (prof) prof_pre += prof_tk_ - prof_tp_;
    // ---- pipeline (16-entry L1-resident direct-mapped cache over (pr, pipe_gen, cls))
    static struct { Prog *pr; Pipe *pp; uint32_t gen, tab_gen; uint8_t cls; } lp_cache[16];
    uint32_t lp_slot = (uint32_t)((((uintptr_t)pr >> 6) ^ st.pipe_gen ^ cls) & 15u);
    bool pp_ok = false;
    if (lp_cache[lp_slot].pp && lp_cache[lp_slot].pr == pr && lp_cache[lp_slot].cls == cls &&
        lp_cache[lp_slot].gen == st.pipe_gen && lp_cache[lp_slot].tab_gen == pipe_tab_gen &&
        atomic_load(&lp_cache[lp_slot].pp->state) == 1) {
        pp = lp_cache[lp_slot].pp;
        pp->last_used = renderer_present_count();
        pp_ok = true;
    } else {
        PipeKey k;
        memset(&k, 0, sizeof k);
        k.prog = pr;
        if (pass_is_discard) {
            // Keep the empty-scissor implementation available for same-scene GPU comparisons.
            static int native_discard = -1;
            if (native_discard < 0) {
                const char *e = getenv("XCDE_NATIVE_DISCARD");
                native_discard = !e || atoi(e) != 0;
            }
            k.raster_discard = native_discard;
        }
        k.ncolor = pass_ncolor;
        if (!k.raster_discard) memcpy(k.color, pass_color, sizeof k.color);
        k.depth = pass_depth;
        k.stencil = pass_stencil;
        k.samples = pass_samples;
        k.attr_mask = pr->vi->attr_mask;
        for (uint32_t am = pr->vi->attr_mask; am; ) {
            int i = __builtin_ctz(am);
            am &= am - 1u;
            uint32_t a = i < st.nattrib ? st.attrib[i] : 0x2E;
            uint32_t fmt = a & 0xFF, stream = (a >> 8) & 0x1F, off = a >> 13;
            if (i >= st.nattrib || fmt == 0 || stream >= 16) {  // unbound attribute: (0, 0, 0, 1) from a constant stream
                k.attr_fmt[i] = VK_FORMAT_R32G32B32A32_SFLOAT;
                k.attr_bind[i] = ZERO_BINDING;
                k.used_streams |= 1u << ZERO_BINDING;
                continue;
            }
            k.attr_fmt[i] = vertex_format_supported(vertex_format(fmt));
            k.attr_off[i] = off;
            k.attr_bind[i] = stream;
            k.used_streams |= 1u << stream;
        }
        for (uint32_t sm = k.used_streams & 0xffffu; sm; ) {
            int s = __builtin_ctz(sm);
            sm &= sm - 1u;
            k.stride[s] = s < st.nstream ? st.stream[s][0] : 0;
            k.divisor[s] = s < st.nstream && k.stride[s] ? st.stream[s][1] : 0;
            if (k.divisor[s] > 1 && !g_vk.divisor) k.divisor[s] = 1;
        }
        if (!g_vk.eds3) {
            for (uint32_t i = 0; i < k.ncolor && i < 8; i++) {
                if (i >= (uint32_t)st.rt.ncolor || !st.rt.color[i] || k.color[i] == VK_FORMAT_UNDEFINED) continue;
                // Targets the fragment shader doesn't output keep their contents on Metal, but are undefined in Vulkan
                // (NVIDIA writes black): mask them. Foliage depth pre-passes left black silhouettes (user 2026-10-08).
                k.write_mask[i] = ((pr->fi->out_mask >> (i * 4)) & 0xF) ? (st.channel_mask >> (i * 4)) & 0xF : 0;
                if (((st.color_state[0] >> i) & 1) && !rt_kind(st.rt.color[i]->format)) {
                    k.blend_on |= (uint8_t)(1u << i);
                    memcpy(k.blend[i], st.blend[i], 8);
                    if (pass_hdr_hud && i == 0) {
                        k.blend[i][3] = 2; // ONE
                        k.blend[i][4] = 6; // ONE_MINUS_SRC_ALPHA
                        k.blend[i][6] = 1; // ADD
                    }
                }
            }
        }
        // [XCDE] T176: NVN ColorState logic op (GL order, as VkLogicOp; COPY = off). Integer / unorm targets only, and
        // blending is off while it is on (GL and Vulkan alike). The probe-lighting index map (640x360 RG32UI) ORs each
        // probe volume's index and weight into a byte slot; without it the last full-screen draw replaced them all.
        if (st.color_state[1] != 3 && st.color_state[1] < 16 && g_vk.logic_op) k.logic_op = (uint8_t)(st.color_state[1] + 1);
        k.a2c = st.ms[0xC] != 0;
        {   // [XCDE] audit: draw state not applied
            for (uint32_t i = 0; i < k.ncolor && i < 8; i++)
                if (((k.blend_on >> i) & 1) && st.blend[i][7]) audit("advanced blend mode %u on target %u ignored (fs %llx)", st.blend[i][7], i, (unsigned long long)audit_fs());
            uint32_t rsamp; memcpy(&rsamp, &st.ms[8], 4);
            if (rsamp > 1) audit("multisample raster samples %u ignored (fs %llx)", rsamp, (unsigned long long)audit_fs());
            if (st.ms[0xE]) audit("coverage to color ignored (fs %llx)", (unsigned long long)audit_fs());
            if (st.ms[0x10]) audit("coverage modulation %u ignored (fs %llx)", st.ms[0x10], (unsigned long long)audit_fs());
            if (st.poly[2] == 0) audit("polygon mode POINT drawn as fill (fs %llx)", (unsigned long long)audit_fs());
            if (st.poly[3] & 3) audit("polygon offset for point/line modes %#x ignored", st.poly[3]);
        }
        k.topo_class = cls;
        k.poly_fill = st.poly[2] != 1;
        pipe_key_canon(&k);  // [XCDE] T195
        uint64_t ph = hash_words(0xcbf29ce484222325ull, &k, sizeof k);
        if (!ph) ph = 1;
        HEnt *pslot = htab_slot(&pipe_tab, ph);
        pp = pslot->val;
        if (!pp) {
            pp = calloc(1, sizeof *pp);
            pp->k = k;
            pp->t_new = SDL_GetTicksNS();
            if (!pslot->key) pipe_tab.n++;
            pslot->key = ph;
            pslot->val = pp;
            atomic_fetch_add(&pp->jobs, 1);
            run_job_urgent(build_pipeline, pp);
            var_record(st.program, p_vkey, p_fkey, &k);  // [XCDE] T163
            if (dump_fs_want() && dump_fs_want() == g_cur_fs_hash) attr_layout_log(&k, dump_fs_want());
        }
        else if (atomic_load(&pp->state) == 3) {  // [XCDE] evicted (pipe_evict): built again, from the warm caches
            pp->how &= 0x80;
            atomic_store(&pp->state, 0);
            atomic_fetch_add(&pp->jobs, 1);
            run_job_urgent(build_pipeline, pp);
            stat_pipe_rebuilt++;
        }
        pp->last_used = renderer_present_count();
        bool prepass_color = st.rt.ncolor > 0 && st.rt.depth && st.ds[0] && !st.ds[1] && st.ds[2] == 3;
        bool critical_pipe = (st.rt.ncolor && st.rt.color[0] && renderer_texture_presented(st.rt.color[0])) ||
                             xfb != 0 || st.raster_discard || prepass_color;
        if (!critical_pipe && st.rt.ncolor && st.rt.color[0]) {
            uint32_t d_inst = (uint32_t)(indexed ? r->x[6] : r->x[4]);
            if (d_inst <= 1 && r->x[2] <= 6 && st.viewport[0][0] == 0 && st.viewport[0][1] == 0 &&
                st.viewport[0][2] >= st.rt.color[0]->width && st.viewport[0][3] >= st.rt.color[0]->height)
                critical_pipe = true;
        }
        uint64_t pipe_budget = critical_pipe ? 0 : pipe_wait_budget_ns();
        if (pipe_budget) pp_ok = wait_ready_budget(&pp->state, pipe_budget);
        else { pp_ok = wait_ready(&pp->state, pp); pb_used_ns += g_last_wait_ns; }
        if (g_last_wait_ns > build_wait_min()) build_wait_log(NULL, pp, g_last_wait_ns);
        if ((pp->how & 0x40) && gpl_optimize_on()) { pp->how &= ~0x40; atomic_fetch_add(&pp->jobs, 1); run_job_low(gpl_optimize, pp); }  // [XCDE] T218: a prelinked pipeline's first draw
        if (pp_ok && atomic_load(&pp->state) == 1) {
            lp_cache[lp_slot].pr = pr; lp_cache[lp_slot].pp = pp; lp_cache[lp_slot].cls = cls;
            lp_cache[lp_slot].gen = st.pipe_gen; lp_cache[lp_slot].tab_gen = pipe_tab_gen;
        }
    }
    kp = &pp->k;
    if (!pp_ok) {
        static int nlog2_;
        if (nlog2_++ < 8) LOG("[vk] pipeline not ready: state %d""%c", (int)atomic_load(&pp->state), 10);
        if (oq_counting) oq_skipped = true;
        SKIPPED(); return;
    }
    if (indexed && !inventory_on) cliff_batch_pending = cliff_batch_try(r, pr);  // [XCDE] T-CLIFF-BATCH (generalized)
    ss_enabled();
    {   // (profiler) how often a draw repeats the previous draw's program / pipeline
        static Pipe *last_pp; static Prog *last_pr;
        prof_same_pipe += pp == last_pp; prof_same_prog += pr == last_pr;
        last_pp = pp; last_pr = pr;
    }
    if (ss_need(SS_PIPE, ss.pipe == pp->pipe)) { ss.pipe = pp->pipe; vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pp->pipe); }
    uint64_t prof_td_ = prof ? SDL_GetTicksNS() : 0;
    if (prof) prof_key += prof_td_ - prof_tk_;

    // ---- depth / stencil / blend / rasterizer (dynamic)
    // [XCDE] Wave 22: skip all 12 per-draw dynamic-state checks in 1 branch when st.dyn_gen & draw key match.
    uint32_t dyn_key = (mode & 0xFFu) | ((uint32_t)native << 8) | ((uint32_t)p_vkey->flip_x << 9) | ((uint32_t)p_vkey->flip_y << 10);
    if (__builtin_expect(!(ss_on && ss.dyn_valid && ss.dyn_gen == st.dyn_gen && ss.dyn_key == dyn_key), 0)) {
        static int nodt = -1;
        if (nodt < 0) nodt = getenv("LARECOMP_NO_DEPTH_TEST") != NULL;
        bool dt = st.ds[0] && !nodt && pass_depth && st.rt.depth;
        if (ss_need(SS_DT, ss.dt == (VkBool32)dt)) { ss.dt = dt; vkCmdSetDepthTestEnable(cb, dt); }
        VkBool32 dw = dt && st.ds[1];
        if (ss_need(SS_DW, ss.dw == dw)) { ss.dw = dw; vkCmdSetDepthWriteEnable(cb, dw); }
        VkCompareOp dop = dt ? compare_fn(st.ds[2]) : VK_COMPARE_OP_ALWAYS;
        static int tol = -1;
        if (tol < 0) tol = getenv("LARECOMP_VK_EQUAL_TOL") != NULL;
        bool equal_tol = dop == VK_COMPARE_OP_EQUAL && tol;
        if (equal_tol) dop = VK_COMPARE_OP_LESS_OR_EQUAL;
        if (ss_need(SS_DOP, ss.dop == dop)) { ss.dop = dop; vkCmdSetDepthCompareOp(cb, dop); }
        bool sten = st.ds[3] && pass_stencil && st.rt.depth;
        static uint64_t ns = ~0ull;
        if (ns == ~0ull) ns = getenv("XCDE_NO_STENCIL_FS") ? strtoull(getenv("XCDE_NO_STENCIL_FS"), NULL, 16) : 0;
        if (ns && st.program->stages[1].code_addr == ns) sten = false;
        if (ss_need(SS_STEN, ss.sten == (VkBool32)sten)) { ss.sten = sten; vkCmdSetStencilTestEnable(cb, sten); }
        if (sten) {
            uint32_t ops = st.ds[5] | st.ds[6] << 8 | st.ds[7] << 16;
            for (int f = 0; f < 2; f++) {
                uint32_t o = f ? ops >> 12 : ops;
                VkStencilFaceFlags face = f ? VK_STENCIL_FACE_BACK_BIT : VK_STENCIL_FACE_FRONT_BIT;
                uint32_t v[7] = {stencil_op(o & 0xF), stencil_op((o >> 8) & 0xF), stencil_op((o >> 4) & 0xF),
                                 compare_fn(f ? st.ds[4] >> 4 : st.ds[4] & 0xF), st.stencil_vmask[f] & 0xFF, st.stencil_mask[f] & 0xFF,
                                 st.stencil_ref[f]};
                if (!ss_need(f ? SS_SFACE1 : SS_SFACE0, !memcmp(v, ss.sface[f], sizeof v))) continue;
                memcpy(ss.sface[f], v, sizeof v);
                vkCmdSetStencilOp(cb, face, (VkStencilOp)v[0], (VkStencilOp)v[1], (VkStencilOp)v[2], (VkCompareOp)v[3]);
                vkCmdSetStencilCompareMask(cb, face, v[4]);
                vkCmdSetStencilWriteMask(cb, face, v[5]);
                vkCmdSetStencilReference(cb, face, v[6]);
            }
        }
        if (ss_need(SS_BC, !memcmp(ss.bc, st.blend_color, sizeof ss.bc))) { memcpy(ss.bc, st.blend_color, sizeof ss.bc); vkCmdSetBlendConstants(cb, st.blend_color); }

        // ---- rasterizer
        uint8_t cull = st.poly[0];
        if (p_vkey->flip_x) cull = 0;
        static int cull3_none = -1;
        if (cull3_none < 0) cull3_none = getenv("LARECOMP_CULL3_NONE") != NULL;
        VkCullModeFlags cm = cull == 1 ? VK_CULL_MODE_FRONT_BIT : cull == 2 ? VK_CULL_MODE_BACK_BIT : (cull == 3 && !cull3_none) ? VK_CULL_MODE_FRONT_AND_BACK : VK_CULL_MODE_NONE;
        if (ss_need(SS_CULL, ss.cull == cm)) { ss.cull = cm; vkCmdSetCullMode(cb, cm); }
        bool ccw = st.poly[1] == 1;
        static int flipw = -1;
        if (flipw < 0) flipw = getenv("LARECOMP_VK_FLIP_WINDING") != NULL;
        bool front_ccw = (ccw != p_vkey->flip_y) != (flipw != 0);
        VkFrontFace ff = front_ccw ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
        if (ss_need(SS_FF, ss.ff == ff)) { ss.ff = ff; vkCmdSetFrontFace(cb, ff); }
        VkPrimitiveTopology tp = native ? topo : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        if (ss_need(SS_TOPO, ss.topo == tp)) { ss.topo = tp; vkCmdSetPrimitiveTopology(cb, tp); }
        VkBool32 pre = st.prim_restart && native && (mode == 3 || mode == 5);
        if (ss_need(SS_PRE, ss.pre == pre)) { ss.pre = pre; vkCmdSetPrimitiveRestartEnable(cb, pre); }
        {
            float f[3] = {0, 0, 0};
            static int off = -1;
            if (off < 0) off = getenv("LARECOMP_NO_DEPTH_BIAS") != NULL;
            bool on = (st.poly[3] & 4) && !off;
            if (on) memcpy(f, st.poly_offset, sizeof f);
            if (equal_tol) { f[1] -= 8; on = true; }
            if (ss_need(SS_DBE, ss.dbe == (VkBool32)on)) { ss.dbe = on; vkCmdSetDepthBiasEnable(cb, on); }
            if (ss_need(SS_DB, !memcmp(ss.db, f, sizeof f))) { memcpy(ss.db, f, sizeof f); vkCmdSetDepthBias(cb, f[1], f[2], f[0]); }
        }
        if (!ns) { ss.dyn_gen = st.dyn_gen; ss.dyn_key = dyn_key; ss.dyn_valid = 1; }
    }
    if (g_vk.eds3) {
        uint32_t eds3_om = pr->no_fs ? 0u : pr->fi->out_mask;
        uint32_t nc = pass_ncolor < 8 ? pass_ncolor : 8;
        if (__builtin_expect(!(ss_on && ss.eds3_valid && ss.eds3_gen == st.eds3_gen &&
                                ss.eds3_hdr_hud == (pass_hdr_hud != NULL) &&
                               ss.eds3_out_mask == eds3_om && ss.eds3_nc == nc), 0)) {
            VkPolygonMode pm = st.poly[2] == 1 ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
            if (ss_need(SS_POLY, ss.poly_mode == pm)) { ss.poly_mode = pm; vkCmdSetPolygonModeEXT(cb, pm); }
            if (nc) {
                VkColorComponentFlags wm[8];
                VkBool32 be[8];
                VkColorBlendEquationEXT eq[8];
                bool any_blend = false;
                for (uint32_t i = 0; i < nc; i++) {
                    if (i >= (uint32_t)st.rt.ncolor || !st.rt.color[i] || pass_color[i] == VK_FORMAT_UNDEFINED) {
                        wm[i] = 0; be[i] = VK_FALSE; continue;
                    }
                    wm[i] = pr->no_fs ? 0 : (((pr->fi->out_mask >> (i * 4)) & 0xF) ? ((st.channel_mask >> (i * 4)) & 0xF) : 0);
                    bool on = ((st.color_state[0] >> i) & 1) && !rt_kind(st.rt.color[i]->format);
                    be[i] = on ? VK_TRUE : VK_FALSE;
                    if (on) {
                        any_blend = true;
                        const uint8_t *b = st.blend[i];
                        eq[i] = (VkColorBlendEquationEXT){
                            .srcColorBlendFactor = blend_factor(b[1]), .dstColorBlendFactor = blend_factor(b[2]),
                            .colorBlendOp = blend_op(b[5]),
                            .srcAlphaBlendFactor = blend_factor(b[3]), .dstAlphaBlendFactor = blend_factor(b[4]),
                            .alphaBlendOp = blend_op(b[6]),
                        };
                        if (pass_hdr_hud && i == 0) {
                            eq[i].srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
                            eq[i].dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                            eq[i].alphaBlendOp = VK_BLEND_OP_ADD;
                        }
                    } else {
                        eq[i] = (VkColorBlendEquationEXT){.srcColorBlendFactor = VK_BLEND_FACTOR_ONE, .dstColorBlendFactor = VK_BLEND_FACTOR_ZERO,
                            .colorBlendOp = VK_BLEND_OP_ADD, .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO,
                            .alphaBlendOp = VK_BLEND_OP_ADD};
                    }
                }
                if (ss_need(SS_WMASK, ss.wmask_n == nc && memcmp(ss.wmask, wm, nc * sizeof wm[0]) == 0)) {
                    ss.wmask_n = nc; memcpy(ss.wmask, wm, nc * sizeof wm[0]);
                    vkCmdSetColorWriteMaskEXT(cb, 0, nc, wm);
                }
                if (ss_need(SS_BLENDE, ss.blende_n == nc && memcmp(ss.blende, be, nc * sizeof be[0]) == 0)) {
                    ss.blende_n = nc; memcpy(ss.blende, be, nc * sizeof be[0]);
                    vkCmdSetColorBlendEnableEXT(cb, 0, nc, be);
                }
                if (any_blend && ss_need(SS_BLENDEQ, ss.blendeq_n == nc && memcmp(ss.blendeq, eq, nc * sizeof eq[0]) == 0)) {
                    ss.blendeq_n = nc; memcpy(ss.blendeq, eq, nc * sizeof eq[0]);
                    vkCmdSetColorBlendEquationEXT(cb, 0, nc, eq);
                }
            }
            ss.eds3_hdr_hud = pass_hdr_hud != NULL;
            ss.eds3_gen = st.eds3_gen; ss.eds3_out_mask = eds3_om; ss.eds3_nc = nc; ss.eds3_valid = 1;
        }
    }

    // ---- textures first (their scales feed the widescreen decision and the rscale table), then the viewport
    float *vp = st.viewport[0];
    float zn = st.depth_range[0][0], zf = st.depth_range[0][1];
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0; vp_wide = 0;
    float tint[8] = {0};
    // fragment textures are bound before deciding the viewport (tex_sc / tex_wh), rscale depends on the decision:
    // build the vertex set now and the fragment set after the decision (stage_set fills tex_sc for stage 1).
    if (prof) prof_dyn += SDL_GetTicksNS() - prof_td_;
    if (xfb) {  // [XCDE] T134: where this draw's vertices go (appended after what the capture already holds)
        uint32_t xfirst = (uint32_t)r->x[1], xcount = (uint32_t)r->x[2], xbase = (uint32_t)r->x[3], xinst = r->x[4] ? (uint32_t)r->x[4] : 1;
        uint64_t at = st.xfb_buf[0].addr + st.xfb_written, end = st.xfb_buf[0].addr + st.xfb_buf[0].size;
        memset(g_xfbp, 0, sizeof g_xfbp);
        g_xfbp[0] = (uint32_t)((at - HEAP_BASE) / 4); g_xfbp[1] = xbase; g_xfbp[2] = xcount; g_xfbp[3] = xfirst;
        g_xfbp[4] = (uint32_t)((end - HEAP_BASE) / 4);
        uint64_t bytes = (uint64_t)xcount * xinst * p_vkey->xfb_stride;
        if (at < end) vc_mark_gpu(at - HEAP_BASE, (at + bytes < end ? at + bytes : end) - HEAP_BASE);
        if (at < end) { xfb_at = at; xfb_bytes = bytes; }
        st.xfb_written += bytes;
        if (g_debug_frame) LOG("[xfb] vs %llx -> %llx (+%llu bytes, %u x %u, stride %u)\n", (unsigned long long)st.program->stages[0].code_addr,
                               (unsigned long long)at, (unsigned long long)bytes, xcount, xinst, p_vkey->xfb_stride);
    }
    PROF_T0();
    if (__builtin_expect(pr->has_scaled_gather, 0)) hr_decide(pr->fi);  // [XCDE] #96 half-res grid
    else { g_hr.on = g_hr.vs_hit = false; }
    static struct { Prog *pr; uint64_t gen; VkDescriptorSet set; } lvs_cache[16];
    static struct { Prog *pr; uint64_t gen; VkDescriptorSet set; float rs0[4]; } lfs_cache[16];
    uint32_t ds_slot = (uint32_t)(((uintptr_t)pr >> 6) & 15u);
    VkDescriptorSet vset;
    if (ss_on && lvs_cache[ds_slot].pr == pr && lvs_cache[ds_slot].gen == g_stage_desc_gen[0] &&
        !xfb && !g_hr.on && !pr->vi->uses_gmem_store &&
        (pr->push_set != 0 || (ss.push_known && ss.push_layout == pr->layout && ss.push_set == 0))) {
        vset = lvs_cache[ds_slot].set;
    } else {
        vset = stage_set_ex(pr, pr->set_layout[0], 0, 0, pr->vi, NULL, NULL, 0, 0, 0, NULL,
                            pr->push_set == 0 ? cb : VK_NULL_HANDLE, VK_PIPELINE_BIND_POINT_GRAPHICS);
        if (!xfb && !g_hr.on && !pr->vi->uses_gmem_store) {
            lvs_cache[ds_slot].pr = pr; lvs_cache[ds_slot].gen = g_stage_desc_gen[0]; lvs_cache[ds_slot].set = vset;
        } else lvs_cache[ds_slot].pr = NULL;
    }
    PROF_ADD(prof_sets);
    if (ui_box) {  // (classified before the pipeline: GitHub #97)
        vp_sx = vp_sy = box_u;
        vp_ox = box_ox; vp_oy = box_oy;
        vp_wide = wide_ui;
    }
    if (scale_timing_flare) {
        float wax = 0.5f * st.viewport[0][2] * vp_sx + vp_ox;
        float way = 0.5f * st.viewport[0][3] * vp_sy + vp_oy;
        ui_scale_fold(ui_s, wax, way, &vp_sx, &vp_sy, &vp_ox, &vp_oy);
    }
    if (ui_s_draw) {  // [XCDE] GitHub #121: the element shrunk around its anchor (window pixels; scissor follows)
        float wax = ui_s_ax * vp_sx + vp_ox, way = ui_s_ay * vp_sy + vp_oy;
        ui_scale_fold(ui_s, wax, way, &vp_sx, &vp_sy, &vp_ox, &vp_oy);
        // The layout font atlases have a single mip. Sample linearly when
        // their glyphs are minified by the HUD viewport.
        uint64_t font_fs = st.program->stages[1].code_hash;
        if (need_pre_fii && pr->fi->ntex == 1 &&
            (font_fs == 0x8cb487e7c14cf9bbull || font_fs == 0x01d12398c94b9eefull ||
             font_fs == 0xa273bfef2c460957ull) &&
            ((tex_wh[1][0][0] == 2052 && tex_wh[1][0][1] == 2144) ||
             (tex_wh[1][0][0] == 1852 && tex_wh[1][0][1] == 2196)))
            fii[0].sampler = vk_default_sampler(true);
        // the scene under it: its own samples of the window texture, and textures it shows that sample the window
        static int nobd = -1;
        if (nobd < 0) nobd = getenv("XCDE_UI_SCALE_NO_BACKDROP") != NULL;
        for (int i = 0; !nobd && i < pr->fi->ntex && i < 64; i++) {
            NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
            if (!t || pr->fi->tex[i].is_image || pr->fi->tex[i].type != TEXTYPE_2D) continue;
            if (!tex_presented[1][i]) {  // (one the game renders: it may sample the window - the popup's panel)
                if (t->backend && ((TexBackend *)t->backend)->gpu_owned) ui_backdrop_note(t, wax, way, ui_s);
                continue;
            }
            VkImageView v = ui_backdrop_view(t, ui_s, wax, way);
            if (v) { fii[i].imageView = v; fii[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL; }
        }
    } else if (native_landmark_backdrop) {
        // Snapshot the scene before drawing the panel, with an identity transform at 100%.
        VkImageView v = ui_backdrop_view(st.rt.color[0], 1.0f, 0, 0);
        if (v) {
            fii[2].imageView = v;
            fii[2].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        }
    } else if (ui_s != 1.0f && st.rt.ncolor && st.rt.color[0] && !renderer_texture_presented(st.rt.color[0])) {
        const UiBackdropUse *u = ui_backdrop_find(st.rt.color[0]);  // (a texture a shrunk HUD draw shows)
        for (int i = 0; u && i < pr->fi->ntex && i < 64; i++) {
            if (!tex_presented[1][i] || pr->fi->tex[i].is_image || pr->fi->tex[i].type != TEXTYPE_2D) continue;
            NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
            VkImageView v = t ? ui_backdrop_view(t, u->s, u->ax, u->ay) : VK_NULL_HANDLE;
            if (v) { fii[i].imageView = v; fii[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL; }
        }
    }
    if (preview && preview_box[2] > preview_box[0] && preview_box[3] > preview_box[1]) {
        int hit_width, hit_height;
        pass_size(&hit_width, &hit_height);
        float normalized[4] = {
            (preview_box[0] * vp_sx + vp_ox) / (float)hit_width,
            (preview_box[1] * vp_sy + vp_oy) / (float)hit_height,
            (preview_box[2] * vp_sx + vp_ox) / (float)hit_width,
            (preview_box[3] * vp_sy + vp_oy) / (float)hit_height,
        };
        menu_hud_preview_hit(renderer_present_count(), preview_group, normalized);
    }
    float jx = 0, jy = 0;
    if (tmp_enabled()) tmp_draw(pr, &jx, &jy);  // [XCDE] temporal upscaling: the camera, the scene depth, jitter
    if (tmp_enabled()) {  // [XCDE] T215: the game's velocity buffer (gTVelocity of its temporal AA / AO / shadow passes)
        // read at the gTVelocity unit of the game's own readers, found by their code hashes (container names,
        // tools/research/spch_attrs.py + the SPCH layout). Written in the G-buffer pass, also with the game's AA off.
        static const struct { uint64_t h; int unit; } vr[] = {
            {0xbb44ef3b36ad9cebull, 0}, {0x7e44df8503cc1e3dull, 4}, {0x920e4c73a20a21beull, 3}, {0x99e2b215439c052dull, 2},
            {0xfc143ddc53c1c59eull, 0}, {0x1abac2378f5ba855ull, 0}, {0x21ec426dc97769c6ull, 2}, {0xec955aaaac94168aull, 4},
            {0x9afc15fdfd34bf79ull, 5}, {0x565bcdfbb1b87719ull, 5}, {0x7053600a7399c690ull, 4}, {0x1626d8d25e7c6aeeull, 4},
            {0x71721e8cf70be93bull, 2}, {0xe14a094d7bb38c80ull, 2}, {0x5587ed44ae49cb8full, 2}, {0xaf42f7bfcaac8f78ull, 2},
            {0x6c9d5853f7c5ee06ull, 0}};
        uint64_t fh = st.program->stages[1].code_hash;
        for (size_t i = 0; i < sizeof vr / sizeof vr[0]; i++) {
            if (vr[i].h != fh) continue;
            uint64_t h = st.tex[1][vr[i].unit];
            uint32_t tic = h & 0xFFFFF;
            NvnTexture *t = h && st.tpool && tic < (uint32_t)st.tpool->count ? ((NvnTexEntry *)st.tpool->entries)[tic].tex : NULL;
            if (t && t->backend) tmp_set_velocity((TexBackend *)t->backend);
            static int nl, vel_find = -1;
            if (vel_find < 0) vel_find = getenv("XCDE_VEL_FIND") != NULL;
            if (vel_find && nl++ < 8)
                LOG("[vel] fs %016llx (code %llx) unit %d: %ux%u fmt %#x addr %llx\n", (unsigned long long)fh,
                    (unsigned long long)st.program->stages[1].code_addr, vr[i].unit, t ? t->width : 0, t ? t->height : 0,
                    t ? t->format : 0, t ? (unsigned long long)t->addr : 0);
            break;
        }
    }
    {   // camera-attached effects sized for 16:9 are widened with the view (runtime/hle/widescreen.c)
        float k = 1.0f;  // [XCDE] T186: (LAS widened camera-attached effects here; XCDE has none)
        float vx = vp[0] * vp_sx + vp_ox + jx, vw = vp[2] * vp_sx;
        float vy = vp[1] * vp_sy + vp_oy + jy, vh = vp[3] * vp_sy;
        if (vp_wide) {  // [XCDE] GitHub #97: grown by q around its centre; the vertex stage divides clip space by q
            float q = (32.0f + (float)(vp_wide & 0x7F)) / 32.0f;
            if (vp_wide & 0x80) { float c = vy + vh * 0.5f; vh *= q; vy = c - vh * 0.5f; }
            else { float c = vx + vw * 0.5f; vw *= q; vx = c - vw * 0.5f; }
        }
        // [XCDE] GitHub #30: the 3D stage behind the character in Change Equipment (a curved white room) is a finite set
        // of meshes built for the 16:9 view. The menus' camera is widened (#24), so on a wider window it sees the stage's
        // side walls (grey slabs a 16:9 player never sees) and past ~2.5:1 beyond them into the empty clear colour: two
        // big black areas at 32:9. The stage's draws are stretched horizontally around the centre by the whole widening,
        // so the sides show the same backdrop as at 16:9; the character keeps the widened projection (not stretched).
        // The stage is recognised by its room piece (program 819e5a77f05e6b53 / abbca1f7a525f972, drawn only there);
        // its other pieces by their vertex programs, only after the room in the same frame (one of them is a generic
        // static-model program; the field is not rendered while the menu shows its stage). XCDE_MENU_ROOM_STRETCH=0 turns it off.
        if (!ui_box && pass_sx > pass_sy * 1.01f && st.rt.ncolor && st.rt.color[0] && menu_stage_draw()) {
            float q = pass_sx / pass_sy;  // (the widened view in 16:9 widths)
            float c = vx + vw * 0.5f;
            vw *= q; vx = c - vw * 0.5f;
            static int logged;
            if (!logged++) LOG("[wide] menu stage stretched x%.3f to the 16:9 backdrop (#30)\n", (double)q);
        }
        set_viewport(vx, vy, vw, vh, zn, zf);
        if (g_debug_frame) {
            VkRect2D sr = scissor_rect();
            LOG("[draw]   vp %.2f %.2f %.2f %.2f (stretch %.3f, fs hash %016llx) scissor %d %d %u %u | guest sc %d %d %d %d | pass %ux%u s %.4f %.4f | code %016llx %016llx\n",
                vx, vp[1] * vp_sy + vp_oy, vw, vp[3] * vp_sy, k, (unsigned long long)g_cur_fs_hash, sr.offset.x, sr.offset.y,
                sr.extent.width, sr.extent.height, st.scissor[0][0], st.scissor[0][1], st.scissor[0][2], st.scissor[0][3], pass_w, pass_h,
                vp_sx, vp_sy, (unsigned long long)st.program->stages[0].code_hash, (unsigned long long)st.program->stages[1].code_hash);
        }
    }
    if (st.raster_discard) {  // Set the dynamic scissor for both the native and fallback pipelines.
        VkRect2D z = {{0, 0}, {0, 0}};
        if (ss_need(SS_SC, !memcmp(&z, &ss.sc, sizeof z))) { ss.sc = z; vkCmdSetScissor(cb, 0, 1, &z); }
    } else {
        apply_scissor();
    }
    float rs0[4] = {vp_sx, vp_sy, vp_ox, vp_oy};
    uint64_t prof_t1_ = prof ? SDL_GetTicksNS() : 0;
    VkDescriptorSet fset;
    bool dynamic_hdr_settings = pr->fs_code_hash == 0xa7e0523761a10e91ull ||
                                pr->fs_code_hash == 0x67f9fe4b5f734db1ull;
    if (!pr->hdr_lut && !dynamic_hdr_settings && ss_on && lfs_cache[ds_slot].pr == pr && lfs_cache[ds_slot].gen == g_stage_desc_gen[1] && !need_pre_fii && !ui_s_draw &&
        !g_draw_wide_remap && !g_hr.on && !draw_feedback_mask && !nfeedback && !pr->fi->uses_gmem_store &&
        memcmp(lfs_cache[ds_slot].rs0, rs0, 16) == 0 &&
        (pr->push_set != 1 || (ss.push_known && ss.push_layout == pr->layout && ss.push_set == 1))) {
        fset = lfs_cache[ds_slot].set;
    } else {
        fset = stage_set_ex(pr, pr->set_layout[1], 1, 1, pr->fi, rs0, tint, 0, 0, 0, need_pre_fii ? fii : NULL,
                            pr->push_set == 1 ? cb : VK_NULL_HANDLE, VK_PIPELINE_BIND_POINT_GRAPHICS);
        if (!pr->hdr_lut && !dynamic_hdr_settings && !need_pre_fii && !ui_s_draw && !g_draw_wide_remap && !g_hr.on && !draw_feedback_mask && !nfeedback && !pr->fi->uses_gmem_store) {
            lfs_cache[ds_slot].pr = pr; lfs_cache[ds_slot].gen = g_stage_desc_gen[1]; lfs_cache[ds_slot].set = fset;
            memcpy(lfs_cache[ds_slot].rs0, rs0, 16);
        } else lfs_cache[ds_slot].pr = NULL;
    }
    if (prof) prof_sets += SDL_GetTicksNS() - prof_t1_;
    VkDescriptorSet sets[3] = {vset, fset, VK_NULL_HANDLE};
    if (pr->gi) sets[2] = stage_set(pr, pr->set_layout[2], 2, 2, pr->gi, NULL, NULL, 0, 0, 0, NULL);  // [XCDE] geometry
    if (pr->push_set == 1) {
        vk_bind_graphics_sets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->layout, 0, 1, &sets[0], 0, NULL);
        if (pr->gi) vk_bind_graphics_sets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->layout, 2, 1, &sets[2], 0, NULL);
    } else if (pr->push_set == 0) {
        vk_bind_graphics_sets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->layout, 1, pr->gi ? 2 : 1, &sets[1], 0, NULL);
    } else {
        vk_bind_graphics_sets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->layout, 0, pr->gi ? 3 : 2, sets, 0, NULL);  // (always new sets)
    }
    if (!xfb && pr->vi->uses_gmem_store) vc_mark_sbufs(0);
    if (pr->fi->uses_gmem_store) vc_mark_sbufs(1);
    if (pr->gi && pr->gi->uses_gmem_store) vc_mark_sbufs(2);
    fast_ok = native && !ui_box && !ui_s_draw && !xfb && !st.raster_discard && !pass_is_discard && !stg_writer && !pr->has_images &&
              !draw_feedback_mask && !fbb_region_bound && !pr->vi->uses_gmem_store && !pr->fi->uses_gmem_store &&
              (!pr->gi || !pr->gi->uses_gmem_store) &&
              !(st.rt.ncolor && st.rt.color[0] && renderer_texture_presented(st.rt.color[0])) &&
              !ct_on() && !g_debug_frame && !g_gpuprof_frame && !ck_on();
    if (fast_ok) {
        fast_gen = g_fast_gen;
        fast_pass_seq = pass_seq_no;
        fast_pr = pr;
        fast_pp = pp;
        fast_mode = mode;
        fast_indexed = indexed;
    }

fast_draw_vtx:;
    uint64_t prof_t2_ = prof ? SDL_GetTicksNS() : 0;
    // This path replaces the per-range vertex cache for eligible buckets. Keep
    // the original guest offsets available until the culling job is built.
    bool use_vertex_cache = !(gpu_draw_geometry && indexed && native &&
        (mode == 4 || mode == 5) && cull_eligible(pr));
    // ---- indices (copied; the largest index bounds the vertex data copied below)
    uint32_t first = 0, count = (uint32_t)r->x[2], inst, base_inst, max_index = 0;
    int32_t base_vertex = 0;
    VkSpan ib = {0};
    VkIndexType itype_vk = VK_INDEX_TYPE_UINT32;
    uint32_t icount = 0;
    bool use_index = indexed || !native;
    const void *scan_src = NULL;  // deferred index scan (direct index buffer)
    uint32_t scan_isz = 0, scan_restart = 0;
    if (!indexed) {
        first = (uint32_t)r->x[1]; base_inst = (uint32_t)r->x[3]; inst = (uint32_t)r->x[4] ? (uint32_t)r->x[4] : 1;
        max_index = first + count;
        if (!native) {
            uint32_t *e = expand_indices(mode, count, NULL, 0, first, &icount);
            ib = vk_transient_copy(e, (uint64_t)icount * 4 + 4, 4);
            // T260: expansion scratch is retained by the render thread.
        }
    } else {
        uint32_t itype = (uint32_t)r->x[1];
        uint64_t iaddr = r->x[3];
        base_vertex = (int32_t)r->x[4];
        base_inst = (uint32_t)r->x[5];
        inst = (uint32_t)r->x[6] ? (uint32_t)r->x[6] : 1;
        if (cliff_batch_pending.draws > 1) inst = cliff_batch_pending.instances;  // [XCDE] T-CLIFF-BATCH
        const void *src = (const void *)(uintptr_t)iaddr;
        uint32_t restart = st.prim_restart ? st.restart_index : 0xFFFFFFFFu;
        if (native && itype != 0) {
            uint32_t isz = itype == 1 ? 2 : 4;
            itype_vk = itype == 1 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
            icount = count;
            if (iaddr % isz == 0 && guest_direct_with_cache(iaddr, (uint64_t)count * isz, &ib.buf, &ib.off, use_vertex_cache)) {
                scan_src = src; scan_isz = isz; scan_restart = restart;  // max_index only if a stream gets copied
            } else {
                ib = vk_transient_copy(src, (uint64_t)count * isz + 4, 4);
                if (isz == 2) { const uint16_t *s = src; for (uint32_t i = 0; i < count; i++) if (s[i] > max_index && s[i] != (uint16_t)restart) max_index = s[i]; }
                else { const uint32_t *s = src; for (uint32_t i = 0; i < count; i++) if (s[i] > max_index && s[i] != restart) max_index = s[i]; }
            }
        } else if (native) {  // 8-bit indices: widen to 16
            ib = vk_transient((uint64_t)count * 2 + 4, 4);
            uint16_t *w = ib.ptr;
            const uint8_t *s = src;
            for (uint32_t i = 0; i < count; i++) { w[i] = s[i] == 0xFF && st.prim_restart ? 0xFFFF : s[i]; if (s[i] > max_index && w[i] != 0xFFFF) max_index = s[i]; }
            itype_vk = VK_INDEX_TYPE_UINT16;
            icount = count;
        } else {
            uint32_t *e = expand_indices(mode, count, src, (int)itype, 0, &icount);
            for (uint32_t i = 0; i < icount; i++) if (e[i] > max_index) max_index = e[i];
            ib = vk_transient_copy(e, (uint64_t)icount * 4 + 4, 4);
            // T260: expansion scratch is retained by the render thread.
        }
        if (!scan_src) {
            max_index += 1;
            if (base_vertex > 0) max_index += (uint32_t)base_vertex;
        }
    }
    if (g_debug_frame && indexed && getenv("XCDE_TRACE_IDX")) {  // [XCDE] the index data this draw reads
        const uint8_t *ip = (const uint8_t *)(uintptr_t)r->x[3]; uint32_t itype = (uint32_t)r->x[1];
        LOG("[idx] itype %d count %u base_vertex %d native %d :", (int)itype, count, base_vertex, (int)native);
        for (uint32_t i = 0; i < 6 && ip; i++) LOG(" %u", itype == 1 ? ((const uint16_t *)ip)[i] : itype == 2 ? ((const uint32_t *)ip)[i] : ip[i]);
        LOG("\n");
    }
    if (use_index && ss_need(SS_IB, ss.ib == ib.buf && ss.io == ib.off && ss.it == itype_vk)) {
        ss.ib = ib.buf; ss.io = ib.off; ss.it = itype_vk;
        vkCmdBindIndexBuffer(cb, ib.buf, ib.off, itype_vk);
    }

    // ---- vertex streams: the range this draw can read, copied once per submission
    // [XCDE] Perf: batch contiguous dirty streams into a single vkCmdBindVertexBuffers2 call,
    // iterate only used_streams bits via ctz, and skip 272B debug-array zeroing on non-debug frames.
    uint64_t dbg_vb_addr[17], dbg_vb_len[17];  // [XCDE] XCDE_DUMP_VB
    if (__builtin_expect(g_debug_frame, 0)) { memset(dbg_vb_addr, 0, sizeof dbg_vb_addr); memset(dbg_vb_len, 0, sizeof dbg_vb_len); }
    VkBuffer vb_bufs[17];
    VkDeviceSize vb_offs[17], vb_szs[17];
    uint32_t vb_dirty = 0;
    for (uint32_t sm = kp->used_streams & 0x1ffffu; sm; ) {
        int s = __builtin_ctz(sm);
        sm &= sm - 1u;
        VkSpan sp;
        VkDeviceSize span_size = VK_WHOLE_SIZE;  // (T173: bytes this binding may read)
        if (s == ZERO_BINDING) {
            static const float zero[4] = {0, 0, 0, 1};
            sp = vk_transient_copy(zero, 16, 16);
        } else {
            Range v = st.vbuf[s];
            bool audit_instance = instance_audit && kp->divisor[s] && v.addr;
            if (__builtin_expect(g_debug_frame, 0)) { dbg_vb_addr[s] = v.addr; dbg_vb_len[s] = v.size; }
            VkBuffer dbuf;
            VkDeviceSize doff;
            if (v.addr && v.size && guest_direct_with_cache(v.addr, v.size, &dbuf, &doff, use_vertex_cache)) {
                // [XCDE] T173: bound with the stream's own size - fetches past it read 0 (robustBufferAccess2), as
                // on Maxwell. Unbounded, a 4-byte per-object opacity stream read the guest memory after it.
                VkDeviceSize vsz = g_vk.robust2 ? v.size : VK_WHOLE_SIZE;
                if (g_direct_limit != ~0ull && (vsz == VK_WHOLE_SIZE || vsz > g_direct_limit)) vsz = g_direct_limit;  // (T175 mirror end)
                if (ss_on && (ss.vb_known >> s & 1) && ss.vb[s] == dbuf && ss.vo[s] == doff && ss.vsz[s] == vsz) continue;
                if (audit_instance) {
                    if (dbuf == gmem_buf) instance_heap_binds++;
                    else instance_cached_binds++;
                }
                ss.vb[s] = dbuf; ss.vo[s] = doff; ss.vsz[s] = vsz; ss.vb_known |= 1u << s;
                vb_bufs[s] = dbuf; vb_offs[s] = doff; vb_szs[s] = vsz; vb_dirty |= 1u << s;
                continue;
            }
            if (scan_src) {  // copying after all: the index scan bounds the copy
                if (scan_isz == 2) { const uint16_t *q = scan_src; for (uint32_t i = 0; i < icount; i++) if (q[i] > max_index && q[i] != (uint16_t)scan_restart) max_index = q[i]; }
                else { const uint32_t *q = scan_src; for (uint32_t i = 0; i < icount; i++) if (q[i] > max_index && q[i] != scan_restart) max_index = q[i]; }
                max_index += 1;
                if (base_vertex > 0) max_index += (uint32_t)base_vertex;
                scan_src = NULL;
            }
            uint64_t stride = kp->stride[s], need;
            if (!stride) need = 256;
            else if (kp->divisor[s]) need = ((uint64_t)base_inst + inst + kp->divisor[s] - 1) / kp->divisor[s] * stride + 256;
            else need = (uint64_t)max_index * stride + 256;
            if (v.size && need > v.size) need = v.size;
            if (!v.addr) { static const uint8_t zero[256]; sp = vk_transient_copy(zero, 256, 16); }
            else { sp = guest_copy(v.addr, need ? need : 16); span_size = need ? need : 16; }
        }
        VkDeviceSize off = sp.off;
        if (!g_vk.robust2) span_size = VK_WHOLE_SIZE;
        if (ss_on && (ss.vb_known >> s & 1) && ss.vb[s] == sp.buf && ss.vo[s] == off && ss.vsz[s] == span_size) continue;
        if (instance_audit && s != ZERO_BINDING && kp->divisor[s] && st.vbuf[s].addr) instance_ring_binds++;
        ss.vb[s] = sp.buf; ss.vo[s] = off; ss.vsz[s] = span_size; ss.vb_known |= 1u << s;
        vb_bufs[s] = sp.buf; vb_offs[s] = off; vb_szs[s] = span_size; vb_dirty |= 1u << s;
    }
    while (vb_dirty) {
        int start = __builtin_ctz(vb_dirty);
        int s = start;
        while (s < 17 && (vb_dirty & (1u << s))) { vb_dirty &= ~(1u << s); s++; }
        vkCmdBindVertexBuffers2(cb, (uint32_t)start, (uint32_t)(s - start), &vb_bufs[start], &vb_offs[start], &vb_szs[start], NULL);
    }

    if (prof) prof_vtx += SDL_GetTicksNS() - prof_t2_;
    // [XCDE] T-FB-BOUNDS: the deferred snapshot copies of this draw, bounded by its own fragments; then it records again
    if (__builtin_expect(fbb_np != 0, 0)) {
        bool done = fbb_record(pp, pr, cb, use_index, count, inst, first, base_inst, icount, base_vertex);
        if (!done) {
            fbb_fallback();
            vk_end_pass();
        }
        fbb_np = 0;
        st.rt_dirty = true;
        ss_forget();
        fbb_replay = true;
        draw_(r, indexed, save_thumbnail);
        fbb_replay = false;
        return;
    }
    // ---- draw
    // Instanced draws with item spots among their instances (bushsanity: bushes are drawn in batches, each instance's
    int ck_q = -1;  // [XCDE] T143: EQUAL-depth draw check (XCDE_CHECK_EQ)
    if (ck_on() && st.ds[0] && st.ds[2] == 3 && pass_depth && oq_open < 0 && !st.raster_discard) {
        CheckQ *q = &ckq[cur_sub];
        int pi = 0;
        uint64_t vs = st.program->stages[0].code_addr, fs = st.program->stages[1].code_addr;
        while (pi < ck_nprog && (ck_prog[pi].vs != vs || ck_prog[pi].fs != fs)) pi++;
        if (pi == ck_nprog && ck_nprog < CK_PROGS) { ck_prog[pi].vs = vs; ck_prog[pi].fs = fs; ck_nprog++; }
        if (pi < CK_PROGS && q->pool && q->n < CK_MAX) {
            ck_q = (int)q->n;
            q->prog[q->n++] = (uint16_t)pi;
            vkCmdBeginQuery(cb, q->pool, (uint32_t)ck_q, 0);
        }
    }
    bool did_mdi = false;
    // The classifier runs per draw. A batch would reuse its first draw's
    // viewport and anchor for later HUD draws with different geometry.
    if (!ui_box && indexed && cliff_batch_pending.draws == 1 && scan_src != NULL && native && scan_isz >= 2 &&
        g_vk.multi_draw_indirect && !g_debug_frame && !g_gpuprof_frame && ck_q < 0 && !st.xfb_on &&
        !st.raster_discard && !draw_feedback_mask && !fbb_region_bound && !pr->has_images &&
        !pr->vi->uses_gmem_store && !pr->fi->uses_gmem_store && (!pr->gi || !pr->gi->uses_gmem_store) &&
        (ib.off % scan_isz) == 0 && (ib.off / scan_isz) <= UINT32_MAX &&
        (base_inst == 0 || g_vk.draw_indirect_first_instance)) {
        static int mdi_on = -1;
        if (__builtin_expect(mdi_on < 0, 0)) {
            const char *e = getenv("XCDE_MDI_BATCH");
            mdi_on = (!e || atoi(e) != 0) ? 1 : 0;
        }
        uint64_t batch_index_limit = mdi_on ? opaque_batch_index_limit(mode, pr) : 0;
        if (mdi_on && icount <= batch_index_limit) {
            VkDrawIndexedIndirectCommand cmds[256];
            cmds[0] = (VkDrawIndexedIndirectCommand){
                .indexCount = icount,
                .instanceCount = inst,
                .firstIndex = (uint32_t)(ib.off / scan_isz),
                .vertexOffset = base_vertex,
                .firstInstance = base_inst,
            };
            uint32_t nmdi = 1;
            const CmdRec *q = (const CmdRec *)((const uint8_t *)r + r->size);
            const CmdRec *mdi_next = q;
            const CmdRec *ordinary_next = NULL;
            uint32_t ordinary_count = 0;
            bool replay_state = false;
            bool depth_changed = false, depth_merged = false;
            uint64_t material_handles[32];
            VkDescriptorImageInfo material_images[MATERIAL_DRAWS * MATERIAL_TEXTURES];
            uint32_t first_itype = (uint32_t)r->x[1];
            for (uint32_t scanned = 0; nmdi < CULL_BUCKET &&
                 nmdi < g_vk.props.limits.maxDrawIndirectCount && scanned < 1024; scanned++) {
                if (q->size < sizeof *q || (q->size & 7) || q->size > 65536) break;
                const void *qx = q->extra;
                if (q->op == CMD_DRAW_ELEMENTS) {
                    if (q->size != sizeof *q || (uint32_t)q->x[0] != mode || (uint32_t)q->x[1] != first_itype) break;
                    uint32_t qc = (uint32_t)q->x[2], qinst = (uint32_t)q->x[6], qbi = (uint32_t)q->x[5];
                    if (!qc || qc > batch_index_limit || !qinst || (qbi && !g_vk.draw_indirect_first_instance)) break;
                    if ((q->x[3] % scan_isz) != 0) break;
                    VkBuffer qbuf; VkDeviceSize qoff;
                    if (!guest_direct_with_cache(q->x[3], (uint64_t)qc * scan_isz, &qbuf, &qoff, use_vertex_cache) ||
                        qbuf != ib.buf || (qoff % scan_isz) != 0 || (qoff / scan_isz) > UINT32_MAX) break;
                    if (ordinary_next && (nmdi == MATERIAL_DRAWS ||
                        !material_row(pr->fi, material_handles, material_images + nmdi * pr->fi->ntex))) break;
                    cmds[nmdi++] = (VkDrawIndexedIndirectCommand){
                        .indexCount = qc,
                        .instanceCount = qinst,
                        .firstIndex = (uint32_t)(qoff / scan_isz),
                        .vertexOffset = (int32_t)q->x[4],
                        .firstInstance = qbi,
                    };
                    depth_merged |= depth_changed;
                    mdi_next = (const CmdRec *)((const uint8_t *)q + q->size);
                } else if (q->op == CMD_BIND_PROGRAM) {
                    NvnProgram *candidate = (NvnProgram *)(uintptr_t)q->x[0];
                    depth_changed = !mdi_same_program(st.program, candidate);
                    if (depth_changed && !mdi_depth_program(pp, pr, candidate)) break;
                    if (candidate != st.program) replay_state = true;
                } else if (q->op == CMD_BIND_TEXTURES) {
                    uint64_t stage = q->x[0], first = q->x[1], count = q->x[2];
                    if (stage >= 6 || first >= 32 || !count || count > 32 - first ||
                        q->size < sizeof *q + count * 8) break;
                    const uint64_t *current = ordinary_next && stage == 1 ? material_handles : st.tex[stage];
                    if (memcmp(current + first, qx, count * 8) != 0) {
                        if (stage != 1 || nmdi >= MATERIAL_DRAWS) break;
                        if (!ordinary_next) {
                            if (!material_eligible(pr) || !material_row(pr->fi, st.tex[1], material_images)) break;
                            ordinary_next = mdi_next;
                            ordinary_count = nmdi;
                            memcpy(material_handles, st.tex[1], sizeof material_handles);
                            for (uint32_t i = 1; i < nmdi; i++)
                                memcpy(material_images + i * pr->fi->ntex, material_images,
                                       (size_t)pr->fi->ntex * sizeof material_images[0]);
                        }
                        memcpy(material_handles + first, qx, count * 8);
                    }
                    replay_state = true;
                } else if (q->op == CMD_BIND_VERTEX_BUFFERS) {
                    if (q->x[0] >= 16 || !q->x[1] || q->x[0] + q->x[1] > 16 ||
                        q->size < sizeof *q + q->x[1] * 16 ||
                        memcmp(&st.vbuf[q->x[0]], qx, q->x[1] * 16) != 0) break;
                } else if (q->op == CMD_BIND_UNIFORM_BUFFERS) {
                    if (q->x[0] >= 6 || q->x[1] >= 18 || !q->x[2] || q->x[1] + q->x[2] > 18 ||
                        q->size < sizeof *q + q->x[2] * 16 ||
                        memcmp(&st.ubuf[q->x[0]][q->x[1]], qx, q->x[2] * 16) != 0) break;
                } else if (q->op == CMD_BIND_VERTEX_STREAM) {
                    if ((int)q->x[0] != st.nstream || q->size < sizeof *q + (size_t)st.nstream * 8 ||
                        (st.nstream && memcmp(st.stream, qx, (size_t)st.nstream * 8) != 0)) break;
                } else if (q->op == CMD_BIND_VERTEX_ATTRIB) {
                    if ((int)q->x[0] != st.nattrib || q->size < sizeof *q + (size_t)st.nattrib * 4 ||
                        (st.nattrib && memcmp(st.attrib, qx, (size_t)st.nattrib * 4) != 0)) break;
                } else if (q->op == CMD_BIND_DEPTH_STENCIL) {
                    if (q->size < sizeof *q + 8 || memcmp(st.ds, qx, 8) != 0) break;
                } else if (q->op == CMD_BIND_POLYGON) {
                    if (q->size < sizeof *q + 4 || memcmp(st.poly, qx, 4) != 0) break;
                } else if (q->op == CMD_BIND_COLOR) {
                    if (q->size < sizeof *q + 4 || memcmp(st.color_state, qx, 4) != 0) break;
                } else if (q->op == CMD_BIND_CHANNEL_MASK) {
                    if (q->size < sizeof *q + 4 || memcmp(&st.channel_mask, qx, 4) != 0) break;
                } else if (q->op == CMD_BIND_BLEND) {
                    if (q->size < sizeof *q + 8) break;
                    unsigned target = ((const uint8_t *)qx)[0] & 7;
                    if (memcmp(st.blend[target], qx, 8) != 0) {
                        if (st.color_state[0] & (1u << target)) break;
                        replay_state = true;
                    }
                } else if (q->op == CMD_SET_VIEWPORTS) {
                    if (q->x[0] != 0 || q->x[1] != 1 || q->size < sizeof *q + 16 ||
                        memcmp(st.viewport[0], qx, 16) != 0) break;
                } else if (q->op == CMD_SET_SCISSORS) {
                    if (q->x[0] != 0 || q->x[1] != 1 || q->size < sizeof *q + 16 ||
                        memcmp(st.scissor[0], qx, 16) != 0) break;
                } else {
                    break;
                }
                q = (const CmdRec *)((const uint8_t *)q + q->size);
            }
            bool materials = false;
            if (ordinary_next && nmdi > ordinary_count) {
                materials = material_pipeline(pp);
                if (!materials) {
                    nmdi = ordinary_count;
                    mdi_next = ordinary_next;
                }
            }
            if (nmdi > 1) {
                if (ss_need(SS_IB, ss.ib == ib.buf && ss.io == 0 && ss.it == itype_vk)) {
                    ss.ib = ib.buf; ss.io = 0; ss.it = itype_vk;
                    vkCmdBindIndexBuffer(cb, ib.buf, 0, itype_vk);
                }
                CullGeometry geometry = {0};
                VkDescriptorBufferInfo culled = (mode == 4 || mode == 5) ?
                    mdi_cull(kp, ib.buf, scan_isz, cmds, nmdi, &geometry, materials) : (VkDescriptorBufferInfo){0};
                if (geometry.has_index || geometry.vertex_mask) {
                    VkBuffer buffer = sub()->geometry;
                    if (geometry.has_index)
                        vkCmdBindIndexBuffer(cb, buffer, geometry.index, itype_vk);
                    for (uint32_t bindings = geometry.vertex_mask; bindings; bindings &= bindings - 1) {
                        uint32_t stream = __builtin_ctz(bindings);
                        vkCmdBindVertexBuffers2(cb, stream, 1, &buffer, &geometry.vertex[stream], &ss.vsz[stream], NULL);
                    }
                }
                VkSpan ind = culled.buffer ? (VkSpan){0} :
                    vk_transient_copy(cmds, (uint64_t)nmdi * sizeof cmds[0], 4);
                VkDescriptorSet mat_set = VK_NULL_HANDLE;
                if (materials) {
                    VkDeviceSize bytes = nmdi * sizeof(uint32_t);
                    VkDescriptorBufferInfo ids = {culled.buffer, culled.offset + CULL_MATERIAL_OFFSET, bytes};
                    if (!culled.buffer) {
                        uint32_t slots[MATERIAL_DRAWS];
                        for (uint32_t i = 0; i < nmdi; i++) slots[i] = i;
                        VkSpan copy = vk_transient_copy(slots, bytes, g_vk.props.limits.minStorageBufferOffsetAlignment);
                        ids = (VkDescriptorBufferInfo){copy.buf, copy.off, bytes};
                    }
                    mat_set = material_set(pr, material_images, nmdi, ids);
                    material_buckets++;
                    material_gpu_buckets += culled.buffer != VK_NULL_HANDLE;
                }
                bool guest_depth = !materials && guest_depth_only(cb, pp, pr, depth_merged);
                if (depth_merged) shared_depth_buckets++;
                bool prepass = !guest_depth && mdi_depth_begin(cb, pp, nmdi, materials);
                if (prepass) {
                    if (culled.buffer) {
                        draw_culled_bucket(cb, culled, CULL_DEPTH_OFFSET, nmdi);
                        sorted_depth_groups++;
                    } else {
                        vkCmdDrawIndexedIndirect(cb, ind.buf, ind.off, nmdi, sizeof cmds[0]);
                    }
                    mdi_depth_color(cb, pp, materials);
                    if (materials)
                        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->material_layout,
                            2, 1, &mat_set, 0, NULL);
                } else if (materials) {
                    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pp->material_pipe);
                    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->material_layout,
                        2, 1, &mat_set, 0, NULL);
                }
                if (culled.buffer) {
                    bool sorted = guest_depth && !oq_counting && !ss.sten &&
                        (ss.dop == VK_COMPARE_OP_LESS || ss.dop == VK_COMPARE_OP_LESS_OR_EQUAL ||
                         ss.dop == VK_COMPARE_OP_GREATER || ss.dop == VK_COMPARE_OP_GREATER_OR_EQUAL);
                    if (sorted) sorted_depth_groups++;
                    draw_culled_bucket(cb, culled, sorted ? CULL_DEPTH_OFFSET : CULL_COLOR_OFFSET, nmdi);
                } else {
                    vkCmdDrawIndexedIndirect(cb, ind.buf, ind.off, nmdi, sizeof cmds[0]);
                }
                if (prepass) {
                    vkCmdSetDepthWriteEnable(cb, ss.dw);
                    vkCmdSetDepthCompareOp(cb, ss.dop);
                }
                if (guest_depth || materials) vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pp->pipe);
                if (geometry.has_index) ss.known &= ~SS_IB;
                ss.vb_known &= ~geometry.vertex_mask;
                mdi_batch_pending.draws = nmdi;
                mdi_batch_pending.next = mdi_next;
                mdi_batch_pending.replay_state = replay_state;
                did_mdi = true;
            }
        }
    }
    if (!did_mdi) {
        bool guest_depth = guest_depth_only(cb, pp, pr, false);
        if (!use_index) vkCmdDraw(cb, count, inst, first, base_inst);
        else vkCmdDrawIndexed(cb, icount, inst, 0, base_vertex, base_inst);
        if (guest_depth) vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pp->pipe);
    }
    if (gpu_draw_cull && (xfb || pr->vi->uses_gmem_store || pr->fi->uses_gmem_store ||
                          (pr->gi && pr->gi->uses_gmem_store))) {
        Range write = {0};
        if (!pr->fi->uses_gmem_store && (!pr->gi || !pr->gi->uses_gmem_store)) {
            if (xfb && !use_index) {
                write = xfb_write_range(pr, xfb_at, xfb_bytes, first, count, base_inst, inst);
                if (write.size && !pr->vi->xfb_only_store) {
                    Range native_write = xfb_native_write_range(pr);
                    if (native_write.size) cull_note_write(sub(), native_write);
                    else write = (Range){0};
                }
            } else if (!xfb) {
                write = use_index && indexed && native ? indexed_linear_write_range(pr, (uint32_t)r->x[1], base_vertex) :
                    linear_point_write_range(pr, use_index, mode, first, count, inst);
                if (!write.size) write = sparse_point_write_range(kp, mode);
            }
        }
        cull_note_write(sub(), write);
    }
    if (fb_regions) feedback_track_draw(pr, kp);
    if (g_gpuprof_frame && gp_n) {
        if (!gp_draws[gp_n - 1]) {
            size_t l = strlen(gp_label[gp_n - 1]);
            snprintf(gp_label[gp_n - 1] + l, sizeof gp_label[0] - l,
                     ", first fs %016llx (hash %016llx) vs %016llx (count %u instances %u)",
                     (unsigned long long)pr->code[1], (unsigned long long)st.program->stages[1].code_hash,
                     (unsigned long long)pr->code[0], count, inst);
        }
        gp_draws[gp_n - 1]++;
    }
    if (__builtin_expect(bc_on(), 0)) {
        BcDrawSnap snap = {0};
        snap.pass_seq = pass_seq_no;
        snap.vs_hash = st.program->stages[0].code_hash;
        snap.fs_hash = st.program->stages[1].code_hash;
        snap.pipe = pp;
        snap.dyn_gen = st.dyn_gen;
        memcpy(snap.viewport, st.viewport[0], sizeof snap.viewport);
        memcpy(snap.scissor, st.scissor[0], sizeof snap.scissor);
        snap.indexed = indexed;
        snap.mode = mode;
        snap.itype = indexed ? (uint32_t)r->x[1] : 0;
        snap.iaddr = indexed ? r->x[3] : 0;
        snap.count = count;
        snap.base_vertex = base_vertex;
        snap.base_inst = base_inst;
        snap.inst = inst;
        snap.used_streams = kp->used_streams;
        memcpy(snap.stride, kp->stride, sizeof snap.stride);
        memcpy(snap.divisor, kp->divisor, sizeof snap.divisor);
        for (uint32_t sm = kp->used_streams & 0xffffu; sm; ) {
            int s = __builtin_ctz(sm); sm &= sm - 1u;
            snap.vbuf[s] = (BcRange){st.vbuf[s].addr, st.vbuf[s].size};
        }
        snap.used_ubuf_v = pr->vi ? (pr->vi->cbuf_mask >> 3) : 0;
        snap.used_ubuf_f = pr->fi ? (pr->fi->cbuf_mask >> 3) : 0;
        for (uint32_t um = snap.used_ubuf_v & 0x3ffffu; um; ) {
            int u = __builtin_ctz(um); um &= um - 1u;
            snap.ubuf_v[u] = (BcRange){st.ubuf[0][u].addr, st.ubuf[0][u].size};
        }
        for (uint32_t um = snap.used_ubuf_f & 0x3ffffu; um; ) {
            int u = __builtin_ctz(um); um &= um - 1u;
            snap.ubuf_f[u] = (BcRange){st.ubuf[1][u].addr, st.ubuf[1][u].size};
        }
        snap.tex_mask_v = st.tex_bound_mask[0];
        snap.tex_mask_f = st.tex_bound_mask[1];
        memcpy(snap.tex_v, st.tex[0], sizeof snap.tex_v);
        memcpy(snap.tex_f, st.tex[1], sizeof snap.tex_f);
        snap.blend_on = kp->blend_on;
        snap.has_sbuf_or_img = (uint8_t)(pr->has_images || (pr->vi && pr->vi->uses_gmem_store) || (pr->fi && pr->fi->uses_gmem_store) || xfb);
        bc_record_draw(&snap, cliff_batch_pending.draws);
    }
    if (ck_q >= 0) vkCmdEndQuery(cb, ckq[cur_sub].pool, (uint32_t)ck_q);
    if (in_pass && pass_hdr_hud && hdr_map_tile && st.rt.color[0] && st.rt.color[0]->backend)
        vk_hdr_note_field_draw(st.rt.color[0]->backend);
    if (in_pass && !pass_hdr_hud && pass_dbg_rt && st.rt.ncolor == 1 &&
        st.rt.color[0] && st.rt.color[0]->format == 1)
        pass_dbg_rt->hdr_area_map_mask =
            st.program->stages[0].code_hash == 0x4fff713f5728b6a0ull &&
            st.program->stages[1].code_hash == 0x3cd9d61a27c69e0bull;
    if (in_pass && !pass_hdr_hud && st.rt.ncolor && st.rt.color[0] &&
        st.rt.color[0]->width == 640 && st.rt.color[0]->height == 360 && pass_dbg_rt)
        pass_dbg_rt->hdr_menu_blur_linear = menu_blur_linear_output;
    // Keep later feedback blurs on the scene after UI routing has begun.
    if (in_pass && pass_dbg_rt && !pass_hdr_hud && (menu_backdrop || menu_feedback_blur)) {
        // The feedback blur can precede the fading field HUD. Only the actual
        // menu backdrop ends field scaling; the feedback fade arms trim detection.
        if (menu_backdrop) ui_scale_menu_frame = renderer_present_count();
        if (menu_feedback_blur) ui_scale_menu_feedback_frame = renderer_present_count();
        if (g_vk.hdr_output) {
            TexBackend *scene = pass_dbg_rt;
            vk_hdr_note_menu_weight(scene, menu_fade_mask, menu_blur_opacity, menu_backdrop);
            if (g_debug_frame && menu_feedback_blur)
                LOG("[hdr-hud] menu blur vertex opacity %.4f%s\n", menu_blur_opacity,
                    menu_fade_mask ? "" : " (mask unavailable)");
            bool scene_was_pq = vk_hdr_scene_is_pq(scene);
            bool pq_transition = draw_hdr_menu_blur || (menu_feedback_blur && scene_was_pq);
            vk_hdr_note_scene(scene, pq_transition);
        }
        if (g_vk.hdr_output && !vk_hdr_frontend_backdrop(pass_dbg_rt)) {
            bool models = hdr_portrait_grade_frame == renderer_present_count() ||
                          hdr_equipment_room_frame == renderer_present_count();
            // The feedback effect fades between the blur and the existing scene.
            // At the gameplay end of the fade it can leave the PQ image unchanged.
            TexBackend *scene = pass_dbg_rt;
            bool pq_transition = vk_hdr_scene_is_pq(scene);
            vk_hdr_note_frontend_backdrop(scene, models);
            if (g_debug_frame) LOG("[hdr-hud] front-end blur boundary at pass %d%s\n",
                                   debug_pass_no, pq_transition ? " (PQ scene retained)" : "");
            vk_end_pass();
            vk_hdr_split_menu_hud(vk_cmd(), scene, xcde_system_menu_active());
            if (!pq_transition || !vk_hdr_hud_layer(scene))
                vk_hdr_layer_begin(vk_cmd(), scene, true);
            st.rt_dirty = true;
        }
        if (g_vk.hdr_output && menu_feedback_blur && menu_fade_mask && xcde_system_menu_active()) {
            TexBackend *scene = pass_dbg_rt;
            if (in_pass) vk_end_pass();
            vk_hdr_resolve_system_field(vk_cmd(), scene, menu_fade_mask, menu_blur_opacity);
            ss_forget();
            st.rt_dirty = true;
        }
    }
    if (g_vk.hdr_output && in_pass && pass_dbg_rt) {
        // Load, Options and Event Theatre share the front-end footer icon atlas.
        if (!pass_hdr_hud && indexed && count == 4 && inst == 1 && pr->fi->ntex == 1 &&
            st.program->stages[0].code_hash == 0x8035ea9b9af67e59ull &&
            st.program->stages[1].code_hash == 0xb46dac89bce794eaull) {
            NvnTexture *footer = shader_texture_object(1, &pr->fi->tex[0]);
            if (footer && footer->width == 512 && footer->height == 256 && footer->format == 0x4d &&
                (st.color_state[0] & 1) && !st.ds[0] && !st.ds[3] && st.rt.ncolor == 1 &&
                pass_dbg_rt->format == VK_FORMAT_R8G8B8A8_UNORM) {
                extern void vk_hdr_note_frontend(TexBackend *target);
                vk_hdr_note_frontend(pass_dbg_rt);
            }
        }
        // The static loading emblem remains visible when its animated shader
        // skips a draw. Identify the shared emblem texture on the UI quad.
        uint64_t frame = renderer_present_count();
        if (!pass_hdr_hud && !hdr_panel_fill && indexed && count == 6 && inst == 1 &&
            st.program->stages[0].code_hash == 0xa685500922f4ead7ull &&
            st.program->stages[1].code_hash == 0xa7e0523761a10e91ull) {
            loading_backdrop_frame = frame;
            loading_backdrop_image = pass_dbg_rt->image;
        }
        bool loading_backdrop = loading_backdrop_frame == frame &&
                                loading_backdrop_image == pass_dbg_rt->image;
        bool loading_emblem = false;
        if (loading_backdrop && indexed && count == 6 && inst == 1 && pr->fi->ntex == 1 &&
            st.program->stages[1].code_hash == 0x2f27feadc02db328ull) {
            NvnTexture *tex = shader_texture_object(1, &pr->fi->tex[0]);
            loading_emblem = tex && tex->addr == 0x7286821000ull &&
                             tex->width == 248 && tex->height == 504 && tex->format == 0x4d;
        }
        if (pr->hdr_lut && (hdr_portrait_target() || hdr_equipment_grade())) {
            if (hdr_portrait_target()) hdr_portrait_grade_frame = frame;
            pass_dbg_rt->hdr_portrait_frame = vk_hdr_float_hud_supported() ? frame + 1 : 0;
        } else if (pr->hdr_lut)
            vk_hdr_note_scene(pass_dbg_rt, true);
        // The loading emblem is drawn in SDR over the black loading backdrop
        // after the HDR LUT draw. Treat that complete loading frame as SDR.
        else if (pr->code[1] == 0x72c28b6900ull || loading_emblem ||
                 (loading_backdrop && !hdr_map_tile && !hdr_warning_stripes && !hdr_options_slider_fill &&
                  !hdr_save_thumbnail && st.program->stages[0].code_hash == 0x81502cc47d5be13eull &&
                  st.program->stages[1].code_hash == 0x22d2d0ca8e135fe4ull &&
                  indexed && count == 4 && inst == 1))
            vk_hdr_note_scene(pass_dbg_rt, false);
    }
    // The HUD can blend into the same Vulkan rendering instance as the LUT draw.
    // End it now so the snapshot and F9 dump see the scene before any HUD writes.
    // The tip backdrop replaces scene color before the panel and text are drawn.
    // Refresh the HUD baseline after this unblended blur composite.
    bool tip_backdrop = indexed && count == 4 && inst == 1 &&
                        !(st.color_state[0] & 1) &&
                        st.program->stages[0].code_hash == 0x667acba11fccef3full &&
                        st.program->stages[1].code_hash == 0xb46dac89bce794eaull;
    if (g_vk.hdr_output && tip_backdrop && in_pass && pass_dbg_rt &&
        !vk_hdr_tip_layer(pass_dbg_rt) &&
        atomic_load(&hdr_lut_override_loaded)) {
        TexBackend *scene = pass_dbg_rt;
        vk_end_pass();
        vk_hdr_layer_begin(vk_cmd(), scene, true);
        st.rt_dirty = true;
    }
    if (pass_hdr_precise) {
        vk_end_pass();
        st.rt_dirty = true;
    } else if (g_vk.hdr_output && pr->hdr_lut && !hdr_portrait_target() && !hdr_equipment_grade() &&
        in_pass && pass_dbg_rt && pass_dbg_rt->format == VK_FORMAT_R8G8B8A8_UNORM) {
        hdr_ui_scene_target = pass_dbg_rt;
        hdr_ui_scene_frame = renderer_present_count();
        hdr_ui_scene_pending = true;
        vk_end_pass();
        st.rt_dirty = true;
    }
    if (g_debug_frame) {  // [XCDE] debugging: XCDE_SPLIT_DRAWS=<pass>: from that debug pass on, one image per draw (build/pass_NNN.png)
        static int split = -2, split_to = 1 << 30;  // XCDE_SPLIT_DRAWS_TO=<pass>: stop splitting after that debug pass
        if (split == -2) {
            split = getenv("XCDE_SPLIT_DRAWS") ? atoi(getenv("XCDE_SPLIT_DRAWS")) : -1;
            if (getenv("XCDE_SPLIT_DRAWS_TO")) split_to = atoi(getenv("XCDE_SPLIT_DRAWS_TO"));
        }
        if (split >= 0 && debug_pass_no >= split && debug_pass_no <= split_to) { vk_end_pass(); st.rt_dirty = true; }
    }
    stat_draws++, g_draws_total++;
    cum_draws++;
    if (pr->has_image_writes) for (int sg = 0; sg < 2; sg++) {  // [XCDE] #7: a storage-image write ends cached feedback reads
        ShaderInfo *si = sg ? pr->fi : pr->vi;
        for (int i = 0; i < si->ntex; i++)
            if (si->tex[i].is_image && (si->tex[i].image_store || si->tex[i].image_atomic)) { vk_feedback_write_boundary(); break; }
    }
    // [XCDE] T134: a draw whose shaders store to guest memory (XCDE's grass and skinning "writer" point draws) is read by
    // the next draws' vertex fetch; the game issues no barrier in between (Maxwell runs them in order), and Vulkan gives
    // no ordering inside a render pass. Without it the depth prepass drew grass from a half-written vertex buffer, the
    // G-buffer grass then failed its EQUAL depth test: black grass. The next draw starts a new pass behind a full barrier.
    if (stg_writer && in_pass) {  // [XCDE] T-STG-WRITERS: keep the pass open for a following writer
        stg_tail = true;
        stg_tail_seq = pass_seq_no;
        if (stg_defer) xsh_stored(0, (Range){0}, true, true);  // [XCDE] Phase 2B: copied when this pass ends
    } else if (pr->vi->uses_gmem_store || pr->fi->uses_gmem_store || (pr->gi && pr->gi->uses_gmem_store)) {
        vk_end_pass(); st.rt_dirty = true; pass_untracked = !(mem_track_mode() & 1);
        if (nwant || nxsh) {
            if (!xfb && pr->vi->uses_gmem_store) {
                static int sparse_slots = -1;
                if (sparse_slots < 0) {
                    const char *e = getenv("XCDE_SPARSE_MIRROR_SLOTS");
                    sparse_slots = !e || atoi(e) != 0;
                }
                Range target = st.sbuf[0][0];
                bool sparse = sparse_slots && pr->point_writer == WRITER_SPARSE && mode == 0 &&
                    target.size && target.addr >= HEAP_BASE && target.addr - HEAP_BASE <= gmem_size &&
                    target.size <= gmem_size - (target.addr - HEAP_BASE);
                xsh_stored(0, grass_writer_range(pr, use_index, mode, first, count, inst), sparse, false);
            }
            if (pr->fi->uses_gmem_store) xsh_stored(1, (Range){0}, false, false);
            if (pr->gi && pr->gi->uses_gmem_store) xsh_stored(2, (Range){0}, false, false);
        }  // (T197)
    }
    if (__builtin_expect(cw_ver.armed, 0)) cw_verify_check();  // (XCDE_CPU_WRITERS=2)
    if (xfb_bytes || pr->vi->uses_gmem_store || pr->fi->uses_gmem_store || (pr->gi && pr->gi->uses_gmem_store)) atomic_store(&host_read_pending, true);
    gmem_stage_finish(xfb_bytes || pr->vi->uses_gmem_store || pr->fi->uses_gmem_store || (pr->gi && pr->gi->uses_gmem_store));
    if (xfb_bytes) {
        // Transform feedback writes the heap directly, outside the storage bindings
        // checked by cw_gpu_access. Retire overlapping snapshots before vertex fetch.
        if (cw_novr || cw_npend || cw_ndone) {
            uint64_t end = st.xfb_buf[0].addr + st.xfb_buf[0].size;
            uint64_t write_end = xfb_at + xfb_bytes;
            cw_invalidate_gpu_write(xfb_at, write_end < end ? write_end : end, pr->code[0]);
        }
        vk_end_pass();
        st.rt_dirty = true;
        if (!copy_barrier_full()) pass_untracked = !(mem_track_mode() & 1);
        xsh_written(st.xfb_buf[0].addr, st.xfb_buf[0].size, xfb_at, xfb_bytes);
    }  // [XCDE] T175
    if (g_debug_frame && getenv("XCDE_DUMP_VB")) {  // [XCDE] debugging: what each stream holds when the GPU has run this draw
        char code[32]; snprintf(code, sizeof code, "%llx", (unsigned long long)st.program->stages[0].code_addr);
        if (strstr(getenv("XCDE_DUMP_VB"), code)) {
            vk_end_pass();
            renderer_flush();
            LOG("[vb-hash] vs %s inst %u base %u:", code, r->x[4] ? (unsigned)r->x[4] : 1u, (unsigned)r->x[3]);
            for (int s = 0; s < 17; s++) {
                if (!(kp->used_streams & (1u << s)) || s == ZERO_BINDING || !dbg_vb_addr[s]) continue;
                uint64_t n = kp->divisor[s] ? ((uint64_t)base_inst + inst + kp->divisor[s] - 1) / kp->divisor[s] * kp->stride[s] : (uint64_t)(max_index ? max_index : count) * kp->stride[s];
                if (!n || n > (1u << 20)) n = n ? (1u << 20) : 16;
                if (dbg_vb_len[s] && n > dbg_vb_len[s]) n = dbg_vb_len[s];
                const uint8_t *m = (const uint8_t *)(uintptr_t)dbg_vb_addr[s];
                uint64_t h = 1469598103934665603ull;
                for (uint64_t i = 0; i < n; i++) h = (h ^ m[i]) * 1099511628211ull;
                LOG(" s%d %llx+%llu=%08x", s, (unsigned long long)dbg_vb_addr[s], (unsigned long long)n, (unsigned)(h ^ (h >> 32)));
            }
            LOG("\n");
            st.rt_dirty = true;
        }
    }
    if (dump_fs_want() && dump_fs_want() == g_cur_fs_hash) {  // [FIX-TEX] the first bytes of every vertex stream of the first draws with that fragment shader
        static unsigned nd;
        unsigned qd = nd++;
        {   // render state of the draws with the (0,0,1,1) material vs the rest: 8 of each class, then one in 400
            static unsigned sc[2];
            unsigned cn2 = sc[g_mat_blue ? 1 : 0]++;
            if (cn2 < 8 || cn2 % 400 == 0) {
                LOG("[tex-fix] state %s#%u: ncolor %u", g_mat_blue ? "BLUE" : "other", cn2, kp->ncolor);
                for (uint32_t i = 0; i < kp->ncolor && i < 8; i++) LOG(" rt%u(fmt %d mask %x blend %d)", i, (int)kp->color[i], kp->write_mask[i], (kp->blend_on >> i) & 1);
                LOG(" | depth fmt %d stencil fmt %d | ds test %u write %u fn %u stencil %u ref %u | cull %u front %u fill %d | a2c %d samples %u logic %d | vp %g %g %g %g%c",
                    (int)kp->depth, (int)kp->stencil, st.ds[0], st.ds[1], st.ds[2], st.ds[3], (unsigned)st.stencil_ref[0], st.poly[0], st.poly[1], kp->poly_fill, kp->a2c, kp->samples,
                    kp->logic_op, st.viewport[0][0], st.viewport[0][1], st.viewport[0][2], st.viewport[0][3], 10);
            }
        }
        if (qd < 6 || (qd % 200 == 0 && qd < 20000)) {
            LOG("[tex-fix] draw#%u layout:", qd);
            for (int a = 0; a < 32; a++) if (kp->attr_mask & (1u << a)) LOG(" a%d:%u@%u/b%u", a, kp->attr_fmt[a], kp->attr_off[a], kp->attr_bind[a]);
            for (int s2 = 0; s2 < 17; s2++) if (kp->used_streams & (1u << s2)) LOG(" s%d(stride %u div %u)", s2, kp->stride[s2], kp->divisor[s2]);
            LOG("%c", 10);
            LOG("[tex-fix] vertex data, fs %016llx, vs %llx, count %u:", (unsigned long long)g_cur_fs_hash, (unsigned long long)st.program->stages[0].code_addr, (unsigned)count);
            for (int s = 0; s < 17; s++) {
                if (!(kp->used_streams & (1u << s)) || s == ZERO_BINDING || !dbg_vb_addr[s]) continue;
                uint64_t n = (uint64_t)kp->stride[s] * 3;
                if (n > 192) n = 192;
                if (dbg_vb_len[s] && n > dbg_vb_len[s]) n = dbg_vb_len[s];
                const uint8_t *m = (const uint8_t *)(uintptr_t)dbg_vb_addr[s];
                LOG(" s%d(stride %u):", s, kp->stride[s]);
                for (uint64_t i = 0; i < n; i++) LOG("%s%02x", i && i % kp->stride[s] == 0 ? " | " : (i ? " " : " "), m[i]);
            }
            LOG("%c", 10);
        }
    }
    if (g_debug_frame && xfb && getenv("XCDE_DUMP_XFB")) {  // [XCDE] debugging: what the capture holds once this draw ran
        vk_end_pass();
        renderer_flush();
        uint64_t at = (uint64_t)g_xfbp[0] * 4 + HEAP_BASE, bytes = (uint64_t)((uint32_t)r->x[2]) * (r->x[4] ? (uint32_t)r->x[4] : 1) * p_vkey->xfb_stride;
        const uint8_t *m = (const uint8_t *)(uintptr_t)at;
        uint64_t h = 1469598103934665603ull;
        for (uint64_t i = 0; i < bytes; i++) h = (h ^ m[i]) * 1099511628211ull;
        LOG("[xfb-data] %llx +%llu hash %016llx :", (unsigned long long)at, (unsigned long long)bytes, (unsigned long long)h);
        for (int i = 0; i < 24 && (uint64_t)i < bytes; i++) LOG(" %02x", m[i]);
        LOG("\n");
        st.rt_dirty = true;
    }
}

static void hdr_raw_arm_draw(Prog *pr) {
    if (hdr_raw_enabled < 0)
        hdr_raw_enabled = getenv("XCDE_DUMP_HDR_RAW") && atoi(getenv("XCDE_DUMP_HDR_RAW")) != 0;
    extern int vk_hdr_input_pair_mode(void);
    int pair_mode = vk_hdr_input_pair_mode();
    uint64_t frame = renderer_present_count();
    static uint64_t last_pair_frame = UINT64_MAX;
    bool pair_capture = pair_mode >= 0 && last_pair_frame != frame;
    if ((!pair_capture && (!hdr_raw_enabled || !g_hdr_raw_frame_request)) || hdr_raw_pending ||
        !pr || !pr->fi || st.program->stages[1].code_hash != 0xf3cc4fa9087f7b27ull) return;

    TexBackend *draw_rt = st.rt.ncolor && st.rt.color[0] ? (TexBackend *)st.rt.color[0]->backend : NULL;
    for (int i = 0; i < pr->fi->ntex && i < 64; i++) {
        NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
        TexBackend *b = t ? (TexBackend *)t->backend : NULL;
        if (i != 1 || !t || t->format != 0x3f || t->width != 1280 || t->height != 720 || !b || !draw_rt) continue;

        hdr_raw_input = b;
        hdr_raw_output = draw_rt;
        hdr_raw_frame = renderer_present_count();
        hdr_raw_pending = true;
        if (pair_capture) {
            last_pair_frame = frame;
            LOG("[float-input A/B] frame %llu requested %s, actual input format %d\n",
                (unsigned long long)frame, pair_mode ? "FP16" : "packed", b->format);
        }
        g_hdr_raw_frame_request = 0;
        LOG("[hdr-raw] armed frame %llu LUT fs %016llx input addr %llx guest %ux%u fmt %#x backend %ux%u -> output fmt %d backend %ux%u\n",
            (unsigned long long)hdr_raw_frame, (unsigned long long)g_cur_fs_hash, (unsigned long long)t->addr,
            t->width, t->height, t->format, b->width, b->height, draw_rt->format, draw_rt->width, draw_rt->height);
        return;
    }
}

static void debug_draw(Prog *pr, CmdRec *r, bool indexed) {
    if ((st.program->stage_mask & 4) && getenv("XCDE_DUMP_GS")) {  // [XCDE] the geometry shader binary (header + code)
        char fn[128]; snprintf(fn, sizeof fn, "build/gs_%llx.bin", (unsigned long long)st.program->stages[2].code_addr);
        FILE *f = fopen(fn, "wb");
        if (f) { fwrite((const void *)(uintptr_t)(st.program->stages[2].code_addr - 0x80), 1, 0x1080, f); fclose(f); }
    }
    if (st.program->stage_mask & ~3u) LOG("[draw] NOTE program stage mask %#x (stages beyond VS/FS: gs %llx)\n", st.program->stage_mask, (unsigned long long)st.program->stages[2].code_addr);
    LOG("[draw] (pass %d) %s inst %llu mode %llu count %llu prog vs=%llx fs=%llx | vs cb %#x fs cb %#x | rt %d", debug_pass_no, indexed ? "e" : "a",
        (unsigned long long)(indexed ? r->x[6] : r->x[4]), (unsigned long long)r->x[0], (unsigned long long)r->x[2],
        (unsigned long long)st.program->stages[0].code_addr, (unsigned long long)st.program->stages[1].code_addr,
        pr->vi->cbuf_mask, pr->fi->cbuf_mask, st.rt.ncolor);
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i]) LOG(" %ux%u/f%#x@%llx[%p/%p]", st.rt.color[i]->width, st.rt.color[i]->height, st.rt.color[i]->format,
                                (unsigned long long)st.rt.color[i]->addr, (void *)st.rt.color[i], st.rt.color[i]->backend),
                                st.rt.has_cview[i] ? LOG("{tex tgt %u d %u layers %u levels %u; vk layers %u | view m%#x lv %u+%u ly %u+%u tgt %u}", st.rt.color[i]->target, st.rt.color[i]->depth, st.rt.color[i]->layout.layers, st.rt.color[i]->levels, st.rt.color[i]->backend ? ((TexBackend *)st.rt.color[i]->backend)->layers : 0, st.rt.cview[i].setmask, st.rt.cview[i].base_level,
                                                         st.rt.cview[i].num_levels, st.rt.cview[i].min_layer, st.rt.cview[i].num_layers,
                                                         st.rt.cview[i].target) : 0;
    if (st.rt.depth) {
        LOG(" d%#x %p", st.rt.depth->format, (void *)st.rt.depth);
        if (getenv("XCDE_TRACE_RT"))  // [XCDE] the depth target's storage and view (layer / level), for aliasing questions
            LOG(" img %p @%llx %ux%ux%u t%u lv%u view %d/%#x L%u+%u M%u",
                st.rt.depth->backend ? (void *)((TexBackend *)st.rt.depth->backend)->image : NULL, (unsigned long long)st.rt.depth->addr, st.rt.depth->width,
                st.rt.depth->height, st.rt.depth->depth, st.rt.depth->target, st.rt.depth->levels, st.rt.has_dview,
                st.rt.dview.setmask, st.rt.dview.min_layer, st.rt.dview.num_layers, st.rt.dview.base_level);
    }
    if (st.color_state[1] != 3) LOG(" | logicop %u", st.color_state[1]);
    if (st.color_state[2] != 8) LOG(" | atest %u ref %g", st.color_state[2], st.alpha_ref);
    LOG(" | vp %.0f %.0f %.0f %.0f | attrs %#x blend %#x ds %02x%02x%02x poly %02x%02x chmask %08x\n", st.viewport[0][0], st.viewport[0][1],
        st.viewport[0][2], st.viewport[0][3], pr->vi->attr_mask, st.color_state[0], st.ds[0], st.ds[1], st.ds[2], st.poly[0], st.poly[1],
        st.channel_mask);
    if (st.ds[3])  // [XCDE] stencil state (debug frame)
        LOG("[draw]   stencil ops %02x %02x %02x funcs %02x vmask %02x/%02x wmask %02x/%02x ref %02x/%02x\n", st.ds[5], st.ds[6],
            st.ds[7], st.ds[4], st.stencil_vmask[0] & 0xFF, st.stencil_vmask[1] & 0xFF, st.stencil_mask[0] & 0xFF,
            st.stencil_mask[1] & 0xFF, st.stencil_ref[0] & 0xFF, st.stencil_ref[1] & 0xFF);
    if (getenv("XCDE_TRACE_ATTR")) {  // [XCDE] vertex attributes: format, stream, offset, stride and the first vertex's bytes
        for (int i = 0; i < 32; i++) {
            if (!(pr->vi->attr_mask & (1u << i)) || i >= st.nattrib) continue;
            uint32_t a = st.attrib[i], fmt = a & 0xFF, stream = (a >> 8) & 0x1F, off = a >> 13;
            uint32_t stride = stream < (uint32_t)st.nstream ? st.stream[stream][0] : 0;
            LOG("[attr]   a%d fmt %#x stream %u off %u stride %u vbuf %llx+%llx :", i, fmt, stream, off, stride,
                stream < 16 ? (unsigned long long)st.vbuf[stream].addr : 0ull, stream < 16 ? (unsigned long long)st.vbuf[stream].size : 0ull);
            if (stream < 16 && st.vbuf[stream].addr) {
                const uint8_t *p = (const uint8_t *)(uintptr_t)st.vbuf[stream].addr + off;
                for (int k = 0; k < 16; k++) LOG(" %02x", p[k]);
            }
            LOG("\n");
        }
    }
    if (getenv("LARECOMP_DEBUG_DATA")) {  // vertex streams 0-1 and fragment cbufs: the first floats
        for (int s = 0; s < 2; s++) {
            if (!st.vbuf[s].addr) continue;
            const float *v = (const float *)(uintptr_t)st.vbuf[s].addr;
            LOG("[draw]   vbuf%d %llx size %llu:", s, (unsigned long long)st.vbuf[s].addr, (unsigned long long)st.vbuf[s].size);
            for (int k = 0; k < 16; k++) LOG(" %.4g", v[k]);
            LOG("\n");
        }
        for (int c = 3; c < 18; c++) {  // [XCDE] the vertex stage's too
            if (!((pr->vi->cbuf_mask >> c) & 1) || !st.ubuf[0][c - 3].addr) continue;
            const float *u = (const float *)(uintptr_t)st.ubuf[0][c - 3].addr;
            LOG("[draw]   vcb%d %llx size %u:", c, (unsigned long long)st.ubuf[0][c - 3].addr, (unsigned)st.ubuf[0][c - 3].size);
            for (int k = 0; k < 24 && k * 4 < (int)st.ubuf[0][c - 3].size; k++) LOG(" %.6g", u[k]);
            LOG("\n");
        }
        for (int c = 3; c < 18; c++) {
            if (!((pr->fi->cbuf_mask >> c) & 1) || !st.ubuf[1][c - 3].addr) continue;
            const float *u = (const float *)(uintptr_t)st.ubuf[1][c - 3].addr;
            LOG("[draw]   fcb%d %llx size %u:", c, (unsigned long long)st.ubuf[1][c - 3].addr, (unsigned)st.ubuf[1][c - 3].size);
            for (int k = 0; k < 132 && k * 4 < (int)st.ubuf[1][c - 3].size; k++) LOG(" %.6g", u[k]);
            LOG("\n");
        }
        // [XCDE] cbuf 1 is the shader blob's embedded compiler constants (bound straight from guest code memory),
        // and cbuf 0 carries the storage-buffer addresses the shader walks guest memory with (cb0[81..] = s0..):
        // neither is in the guest cbuf list above, so dump them here as floats/words.
        for (int stg = 0; stg < 2; stg++) {
            const NvnShaderStage *ss = &st.program->stages[stg];
            if (!ss->code_addr || !ss->const_size) continue;
            const float *u = (const float *)(uintptr_t)(ss->code_addr + ss->const_offset);
            LOG("[draw]   cb1 %c addr %llx+%u size %u:", stg ? 'f' : 'v', (unsigned long long)ss->code_addr,
                ss->const_offset, ss->const_size);
            for (int k = 0; k < 64 && (uint32_t)(k * 4 + 4) <= ss->const_size; k++) LOG(" %.6g", u[k]);
            LOG("\n");
        }
        for (int stg = 0; stg < 2; stg++) {
            for (int i = 0; i < 4; i++) {
                if (!st.sbuf[stg][i].addr) continue;
                const uint32_t *w = (const uint32_t *)(uintptr_t)st.sbuf[stg][i].addr;
                LOG("[draw]   sbuf %c%d addr %llx size %llu :", stg ? 'f' : 'v', i,
                    (unsigned long long)st.sbuf[stg][i].addr, (unsigned long long)st.sbuf[stg][i].size);
                for (int q = 0; q < 16; q++) LOG(" %08x", w[q]);
                LOG("\n");
            }
        }
    }
    const int dpass = debug_pass_no;  // (saving a texture ends the pass and advances the counter)
    if (getenv("XCDE_STENCIL_HIST") && atoi(getenv("XCDE_STENCIL_HIST")) == dpass) {
        for (int i = 0; i < pr->fi->ntex && i < 64; i++) {
            NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
            if (t && t->backend && renderer_format_has_stencil(t->format)) { debug_stencil_hist((TexBackend *)t->backend, "sampled"); }
        }
    }
    if (getenv("XCDE_DEPTH_HIST") && atoi(getenv("XCDE_DEPTH_HIST")) == dpass && st.rt.depth && st.rt.depth->backend) {
        static int done; if (!done++) debug_depth_hist((TexBackend *)st.rt.depth->backend, "light pass");
    }
    for (int i = 0; i < pr->fi->ntex && i < 64; i++) {  // fragment textures: guest size / format, allocation, scale
        NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
        const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
        if (!t) { LOG("[draw]   tex%d: none\n", i); continue; }
        LOG("[draw]   tex%d: %p %ux%u f%#x lv %u -> %ux%u scale %.4f %.4f%s addr %llx stride %llu flags %#x '%s'\n", i, (void *)t, t->width, t->height, t->format,
            b ? b->levels : 0, b ? b->width : 0, b ? b->height : 0, b ? b->sx : 0, b ? b->sy : 0, b && b->scalable ? " scalable" : "",
            (unsigned long long)t->addr, (unsigned long long)t->stride, t->flags, t->label);
        if (getenv("XCDE_TRACE_RT"))
            LOG("[draw]     tex%d target %u depth %u img %p\n", i, t->target, t->depth, b ? (void *)b->image : NULL);
        // [XCDE] each distinct sampled texture once, as seen by the shader (decoded): XCDE_DUMP_TEX=<pass>, or
        // XCDE_DUMP_TEX_ADDR=<guest address hex> for one texture wherever the debug frame samples it
        bool by_addr = getenv("XCDE_DUMP_TEX_ADDR") && strtoull(getenv("XCDE_DUMP_TEX_ADDR"), NULL, 16) == t->addr;
        if (b && (by_addr || (getenv("XCDE_DUMP_TEX") && atoi(getenv("XCDE_DUMP_TEX")) == dpass))) {
            static void *seen[96]; static int nseen;
            bool dup = false;
            for (int k = 0; k < nseen; k++) dup |= seen[k] == (void *)t;
            if (!dup && nseen < 96) {
                char path[256];
                seen[nseen++] = (void *)t;
                snprintf(path, sizeof path, "build/tex_p%03d_u%02d_%ux%u_f%x_%llx.png", dpass, i, t->width, t->height, t->format, (unsigned long long)t->addr);
                renderer_save_texture_tex((TexBackend *)b, path);
            }
        }
    }
}

// ================================================================== texture copies
typedef struct { uint64_t tex; NvnTextureView view; uint8_t has_view; int32_t region[6]; } TexRefRec;

static void copy_region_dims(NvnTexture *t, const TexRefRec *ref, const FormatInfo **fi, int32_t rg[6], int *level,
                             uint64_t row_stride, uint64_t image_stride, uint64_t *row, uint64_t *img) {
    *fi = nvn_format_info(t->format);
    memcpy(rg, ref->region, sizeof ref->region);
    if (!rg[3]) rg[3] = (int32_t)t->width;
    if (!rg[4]) rg[4] = (int32_t)t->height;
    if (!rg[5]) rg[5] = 1;
    *level = ref->has_view && (ref->view.setmask & 1) ? ref->view.base_level : 0;
    uint32_t wb = ((uint32_t)rg[3] + (*fi)->bw - 1) / (*fi)->bw, hb = ((uint32_t)rg[4] + (*fi)->bh - 1) / (*fi)->bh;
    *row = row_stride ? row_stride : (uint64_t)wb * (*fi)->bpb;
    *img = image_stride ? image_stride : *row * hb;
}

static void copy_buffer_to_texture(uint64_t src, const TexRefRec *dst, uint64_t row_stride, uint64_t image_stride) {
    NvnTexture *t = (NvnTexture *)(uintptr_t)dst->tex;
    snap_reason = "buf2tex"; snapshots_invalidate_target(t);
    if (!t || !src) return;
    alias_before_write(t, 0, "upload");
    vk_end_pass();
    const FormatInfo *fi;
    int32_t rg[6];
    int level;
    uint64_t row, img;
    copy_region_dims(t, dst, &fi, rg, &level, row_stride, image_stride, &row, &img);
    if (g_debug_frame) LOG("[copy] buf->tex %p fmt %#x region %d %d %d %dx%dx%d src %llx row %llu\n", (void *)t, t->format, rg[0], rg[1], rg[2], rg[3], rg[4], rg[5], (unsigned long long)src, (unsigned long long)row);
    { static int tr = -1, n; if (tr < 0) tr = getenv("XCDE_TRACE_MOVIECOPY") != NULL;
      if (tr && src >= HLE_HEAP && src < HLE_HEAP + HLE_HEAP_SIZE && n++ < 40)
          LOG("[copy] movie buf->tex %p fmt %#x %ux%u region %d %d %dx%d src %llx row %llu bpb %u\n", (void *)t, t->format, t->width, t->height, rg[0], rg[1], rg[3], rg[4], (unsigned long long)src, (unsigned long long)row, fi ? fi->bpb : 0); }
    if (!fi || !fi->bpb) return;
    TexBackend *b = vk_tex(t, false);  // prior CPU contents uploaded first
    renderer_mark_gpu_owned(t);
    if (b->aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) return;
    if (b->astc_bw) {  // (blocks would need the CPU decode: not seen in the game yet)
        static int nlog;
        if (nlog++ < 5) LOG("[vk] buffer -> ASTC texture copy skipped (%ux%u)\n", t->width, t->height);
        return;
    }
    bool array = b->layers > 1 && b->depth == 1;
    uint32_t hb = ((uint32_t)rg[4] + fi->bh - 1) / fi->bh, wb = ((uint32_t)rg[3] + fi->bw - 1) / fi->bw;
    uint32_t out_bpb = fi->bpb == 3 ? 4 : fi->bpb;
    uint32_t nz = (uint32_t)rg[5];
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    uint64_t out_row = (uint64_t)wb * out_bpb;
    VkSpan s = vk_transient(out_row * hb * nz, 16);
    for (uint32_t z = 0; z < nz; z++)
        for (uint32_t y = 0; y < hb; y++) {
            const uint8_t *sr = (const uint8_t *)(uintptr_t)(src + (uint64_t)z * img + (uint64_t)y * row);
            uint8_t *dr = (uint8_t *)s.ptr + ((uint64_t)z * hb + y) * out_row;
            if (out_bpb == fi->bpb) memcpy(dr, sr, out_row);
            else for (uint32_t x = 0; x < wb; x++) { memcpy(dr + x * 4, sr + x * 3, 3); dr[x * 4 + 3] = 255; }
        }
    VkBufferImageCopy c = {.bufferOffset = s.off, .bufferRowLength = wb * fi->bw, .bufferImageHeight = hb * fi->bh,
                           .imageSubresource = {b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect,
                                                (uint32_t)level, array ? (uint32_t)rg[2] : 0, array ? nz : 1},
                           .imageOffset = {rg[0], rg[1], array ? 0 : rg[2]},
                           .imageExtent = {(uint32_t)rg[3], (uint32_t)rg[4], array ? 1 : nz}};
    vk_tex_transition(cb, b, VK_IMAGE_LAYOUT_GENERAL);
    vk_watch(b->image, "exec.c:3324 vkCmdCopyBufferToImage"); vkCmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
}

static void copy_texture_to_buffer(const TexRefRec *src, uint64_t dst, uint64_t row_stride, uint64_t image_stride) {
    NvnTexture *t = (NvnTexture *)(uintptr_t)src->tex;
    if (!t || !dst || dst < HEAP_BASE) return;
    t = alias_read(t);
    vk_end_pass();
    const FormatInfo *fi;
    int32_t rg[6];
    int level;
    uint64_t row, img;
    copy_region_dims(t, src, &fi, rg, &level, row_stride, image_stride, &row, &img);
    if (!fi || !fi->bpb || fi->bpb == 3 || row % fi->bpb) return;
    TexBackend *b = vk_tex(t, false);
    float tsx, tsy;
    renderer_texture_scale(t, &tsx, &tsy);
    VkCommandBuffer cb = vk_cmd();
    vk_tex_transition(cb, b, VK_IMAGE_LAYOUT_GENERAL);
    vk_full_barrier(cb);
    VkImage srcimg = b->image;
    VmaAllocation small_mem = NULL;
    if ((tsx != 1 || tsy != 1) && level == 0 && !renderer_format_is_depth(t->format)) {
        // the CPU expects guest-sized texels: filter the scaled allocation down first
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = b->format,
                                .extent = {t->width, t->height, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &srcimg, &small_mem, NULL));
        vk_image_init_layout(cb, srcimg, VK_IMAGE_ASPECT_COLOR_BIT);
        VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {(int32_t)b->width, (int32_t)b->height, 1}},
                          .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {(int32_t)t->width, (int32_t)t->height, 1}}};
        vk_watch(srcimg, "exec.c:3355 vkCmdBlitImage"); vkCmdBlitImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, srcimg, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
        vk_full_barrier(cb);
    }
    bool array = b->layers > 1 && b->depth == 1;
    uint32_t nz = (uint32_t)rg[5];
    uint64_t total = img * nz;
    VkSpan out = vk_readback(total);
    VkBufferImageCopy c = {.bufferOffset = out.off, .bufferRowLength = (uint32_t)(row / fi->bpb) * fi->bw,
                           .bufferImageHeight = (uint32_t)(img / row) * fi->bh,
                           .imageSubresource = {b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect,
                                                (uint32_t)level, array ? (uint32_t)rg[2] : 0, array ? nz : 1},
                           .imageOffset = {rg[0], rg[1], array ? 0 : rg[2]},
                           .imageExtent = {(uint32_t)rg[3], (uint32_t)rg[4], array ? 1 : nz}};
    vkCmdCopyImageToBuffer(cb, srcimg, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    wait_why = "texture -> buffer readback";
    renderer_flush();  // the CPU may read the result right after the fence
    memcpy((void *)(uintptr_t)dst, out.ptr, total);
    if (small_mem) vmaDestroyImage(g_vk.vma, srcimg, small_mem);
}

// [XCDE] T181: the save thumbnail. The game draws a 320x180 RGBA8 target once (one quad) and then reads its guest
// storage on the CPU (block-linear, as the GPU left it) to build the .tmb file; our draws only reach the VkImage, so the
// thumbnail was all zeros. After that draw: wait for the GPU, read level 0 back at guest size and swizzle it into the
// texture's storage. Only for the thumbnail program (fs content hash), once per save: one short stall.
#include "../tegra.h"
static void writeback_texture(NvnTexture *t) {
    t = alias_read(t);
    const FormatInfo *fi = t->layout.fmt;
    if (!t->addr || !fi || fi->bw != 1 || fi->bh != 1 || fi->bpb != 4 || renderer_format_is_depth(t->format)) return;
    vk_end_pass();
    TexBackend *b = vk_tex(t, false);
    VkCommandBuffer cb = vk_cmd();
    vk_tex_transition(cb, b, VK_IMAGE_LAYOUT_GENERAL);
    vk_full_barrier(cb);
    VkImage srcimg = b->image;
    VmaAllocation small_mem = NULL;
    if (b->width != t->width || b->height != t->height) {  // scaled allocation: filter it down to the guest size
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = b->format,
                                .extent = {t->width, t->height, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &srcimg, &small_mem, NULL));
        vk_image_init_layout(cb, srcimg, VK_IMAGE_ASPECT_COLOR_BIT);
        VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {(int32_t)b->width, (int32_t)b->height, 1}},
                          .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {(int32_t)t->width, (int32_t)t->height, 1}}};
        vkCmdBlitImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, srcimg, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
        vk_full_barrier(cb);
    }
    uint64_t total = (uint64_t)t->width * t->height * 4;
    VkSpan out = vk_readback(total);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {t->width, t->height, 1}};
    vkCmdCopyImageToBuffer(cb, srcimg, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    wait_why = "thumbnail readback";
    renderer_flush();
    LevelLayout l = tegra_level(&t->layout, 0);
    tegra_swizzle(out.ptr, (uint8_t *)(uintptr_t)t->addr + l.offset, l.wb, l.hb, 1, 4, l.block_height_log2, l.block_depth_log2);
    if (small_mem) vmaDestroyImage(g_vk.vma, srcimg, small_mem);
    LOG("[t181] thumbnail %ux%u written back to guest storage %llx\n", t->width, t->height, (unsigned long long)t->addr);
}

static void copy_texture(const TexRefRec *src, const TexRefRec *dst, uint64_t flags) {
    if (g_debug_frame) LOG("[copy] tex->tex %p (fmt %#x) -> %p (fmt %#x) flags %llx\n", (void *)(uintptr_t)src->tex, src->tex ? ((NvnTexture *)(uintptr_t)src->tex)->format : 0, (void *)(uintptr_t)dst->tex, dst->tex ? ((NvnTexture *)(uintptr_t)dst->tex)->format : 0, (unsigned long long)flags);
    NvnTexture *st_ = (NvnTexture *)(uintptr_t)src->tex, *dt = (NvnTexture *)(uintptr_t)dst->tex;
    snap_reason = "tex2tex"; snapshots_invalidate_target(dt);
    if (!st_ || !dt) return;
    vk_end_pass();
    if (dl_on == 2) renderer_flush();  // (LARECOMP_VK_DEVLOST_TRACE=2: each copy its own submission, waited on)
    gp_mark(vk_cmd(), "copy texture %ux%u -> %ux%u", st_->width, st_->height, dt->width, dt->height);
    dl_note("copy texture %ux%u f%#x -> %ux%u f%#x (%p -> %p)", st_->width, st_->height, st_->format, dt->width, dt->height,
            dt->format, (void *)st_, (void *)dt);
    TexBackend *s = vk_tex(st_, false), *d = vk_tex(dt, true);
    {
        uint64_t fr_ = renderer_present_count();
        if (s && d && xcde_tmp_tex_carries_scene(true, s->presented, s->tmp_scene_frame, fr_) && !tmp_hud_started()) {
            if (d->presented) tmp_presented_scene_frame = fr_;
            else d->tmp_scene_frame = fr_;
        }
    }
    renderer_mark_gpu_owned(dt);
    if (renderer_texture_presented(dt) && st_->width == dt->width && st_->height == dt->height) renderer_texture_mark_presented(st_);
    renderer_texture_first_write(dt);
    renderer_texture_level_fresh(dt);
    const int32_t *sr = src->region, *dr = dst->region;
    float ssx, ssy, dsx, dsy;
    renderer_texture_scale(st_, &ssx, &ssy);
    renderer_texture_scale(dt, &dsx, &dsy);
    int sx0 = (int)lroundf(sr[0] * ssx), sy0 = (int)lroundf(sr[1] * ssy);
    int dx0 = (int)lroundf(dr[0] * dsx), dy0 = (int)lroundf(dr[1] * dsy);
    int sw = sr[3] ? (int)lroundf(sr[3] * ssx) : (int)s->width, sh = sr[4] ? (int)lroundf(sr[4] * ssy) : (int)s->height;
    int dw = dr[3] ? (int)lroundf(dr[3] * dsx) : (int)d->width, dh = dr[4] ? (int)lroundf(dr[4] * dsy) : (int)d->height;
    uint32_t slv = src->has_view && (src->view.setmask & 1) ? src->view.base_level : 0;
    uint32_t dlv = dst->has_view && (dst->view.setmask & 1) ? dst->view.base_level : 0;
    uint32_t sly = src->has_view && (src->view.setmask & 2) ? src->view.min_layer : 0;
    uint32_t dly = dst->has_view && (dst->view.setmask & 2) ? dst->view.min_layer : 0;
    if (slv >= s->levels || dlv >= d->levels || sly >= s->layers || dly >= d->layers) return;
    {   // whole-image regions are the level's extent, and every region stays inside its level: scaled allocations
        // (internal resolution below 1x) round guest regions past the edge, and out-of-bounds copies / blits are
        // undefined in Vulkan (garbage that changed every frame on NVIDIA: flicker in the depth pyramid's users)
        int slw = (int)level_extent(s->width, slv), slh = (int)level_extent(s->height, slv);
        int dlw = (int)level_extent(d->width, dlv), dlh = (int)level_extent(d->height, dlv);
        if (!sr[3]) sw = slw - sx0;
        if (!sr[4]) sh = slh - sy0;
        if (!dr[3]) dw = dlw - dx0;
        if (!dr[4]) dh = dlh - dy0;
        if (sx0 + sw > slw) sw = slw - sx0;
        if (sy0 + sh > slh) sh = slh - sy0;
        if (dx0 + dw > dlw) dw = dlw - dx0;
        if (dy0 + dh > dlh) dh = dlh - dy0;
        if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
    }
    if (g_debug_frame || ct_on())
        LOG("[copytex] %p %ux%u f%#x lv%u (%d,%d %dx%d) [%ux%u] -> %p %ux%u f%#x lv%u (%d,%d %dx%d) [%ux%u] phys (%d,%d %dx%d) -> (%d,%d %dx%d) flags %llx\n",
            (void *)st_, st_->width, st_->height, st_->format, slv, sr[0], sr[1], sr[3], sr[4], s->width, s->height, (void *)dt, dt->width,
            dt->height, dt->format, dlv, dr[0], dr[1], dr[3], dr[4], d->width, d->height, sx0, sy0, sw, sh, dx0, dy0, dw, dh,
            (unsigned long long)flags);
    if (copy_opt() && sx0 == 0 && sy0 == 0 && dx0 == 0 && dy0 == 0 && sw == (int)s->width && sh == (int)s->height && dw == (int)d->width &&
        dh == (int)d->height && slv == 0 && dlv == 0 && sly == 0 && dly == 0 && alias_make(st_, dt, s, d)) {
        if (ct_on()) LOG("[ct] alias made %p -> %p\n", (void *)st_, (void *)dt);
        return;
    }
    alias_before_write(dt, 0, "copy dst");
    if (naliases) s = alias_read(st_)->backend;
    VkCommandBuffer cb = vk_cmd();
    vk_tex_transition(cb, s, VK_IMAGE_LAYOUT_GENERAL);
    vk_tex_transition(cb, d, VK_IMAGE_LAYOUT_GENERAL);
    vk_full_barrier(cb);
    VkImageAspectFlags sa = s->aspect, da = d->aspect;
    if (s->samples > 1 && d->samples == 1 && sw == dw && sh == dh && s->format == d->format && !(sa & VK_IMAGE_ASPECT_DEPTH_BIT)) {
        VkImageResolve rv = {.srcSubresource = {sa, slv, sly, 1}, .srcOffset = {sx0, sy0, 0}, .dstSubresource = {da, dlv, dly, 1},
                             .dstOffset = {dx0, dy0, 0}, .extent = {(uint32_t)sw, (uint32_t)sh, 1}};
        vk_watch(d->image, "exec.c:3436 vkCmdResolveImage"); vkCmdResolveImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rv);
        return;
    }
    if (s->samples != d->samples) return;
    if (sw == dw && sh == dh && s->format == d->format) {
        VkImageCopy c = {.srcSubresource = {sa, slv, sly, 1}, .srcOffset = {sx0, sy0, 0}, .dstSubresource = {da, dlv, dly, 1},
                         .dstOffset = {dx0, dy0, 0}, .extent = {(uint32_t)sw, (uint32_t)sh, 1}};
        vk_watch(d->image, "exec.c:3443 vkCmdCopyImage"); vkCmdCopyImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
        return;
    }
    // scaled / converting copy: the game builds its depth pyramid this way (nearest), colour copies filter if asked
    bool depth = (sa | da) & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
    if (depth && s->format != d->format) return;
    VkImageBlit bl = {.srcSubresource = {depth ? (sa & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : sa) : sa, slv, sly, 1},
                      .srcOffsets = {{sx0, sy0, 0}, {sx0 + sw, sy0 + sh, 1}},
                      .dstSubresource = {depth ? (da & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : da) : da, dlv, dly, 1},
                      .dstOffsets = {{dx0, dy0, 0}, {dx0 + dw, dy0 + dh, 1}}};
    bool linear = (flags & 1) && !depth && !rt_kind(st_->format);
    {   // [XCDE] T240: a blit needs BLIT_SRC / BLIT_DST on both formats (optimal tiling). NVIDIA has them for the depth
        // formats; other drivers needn't (PokeZ-ARecomp 71ab3ff: RADV's D32_SFLOAT_S8_UINT, which non-NVIDIA GPUs get
        // instead of D24S8) - an unsupported blit is undefined, a GPU fault at worst. Logged once per format and skipped.
        static uint8_t known[256];  // per format: 0 unknown, bit 0 known, bit 1 BLIT_SRC, bit 2 BLIT_DST
        uint8_t fs = 7, fd = 7;
        for (int k = 0; k < 2; k++) {
            VkFormat f = k ? d->format : s->format;
            uint8_t *slot = (unsigned)f < 256 ? &known[f] : NULL, v = slot ? *slot : 0;
            if (!v) {
                VkFormatProperties fp;
                vkGetPhysicalDeviceFormatProperties(g_vk.phys, f, &fp);
                v = 1 | (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT ? 2 : 0) | (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT ? 4 : 0);
                if (slot) *slot = v;
            }
            if (k) fd = v; else fs = v;
        }
        bool ok = (fs & 2) && (fd & 4);
        if (!ok) {
            static int nl;
            if (nl++ < 8) LOG("[vk] blit %d -> %d not supported by the GPU (depth %d): skipped\n", (int)s->format, (int)d->format, (int)depth);
            return;
        }
    }
    dl_note("  blit %p lv%u/%u %ux%u (%d,%d %dx%d) -> %p lv%u/%u %ux%u (%d,%d %dx%d) %s", (void *)s->image, slv, s->levels, s->width,
            s->height, sx0, sy0, sw, sh, (void *)d->image, dlv, d->levels, d->width, d->height, dx0, dy0, dw, dh, linear ? "linear" : "nearest");
    vk_watch(d->image, "exec.c:3456 vkCmdBlitImage"); vkCmdBlitImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
}

// (present helpers and post passes live in runtime/nvn/vulkan/post.c)

// ================================================================== executor (renderer.m exec_list)
// [XCDE] perf: the game submits its whole frame as one or two command lists and waits for the previous frame's fence
// about a frame later. One Vulkan submission per list meant the GPU started only once the render thread had recorded
// all of it: frame time = recording + GPU time (8 + 12.8 ms in the heavy meadow view at 4K: 49 fps at 60). Now the
// recorded work is submitted every XCDE_SUBMIT_DRAWS draws (default 1000; 0 = off) so the GPU runs alongside the
// recording. (An occlusion count split across two submissions reports "visible": safe, as before T139.)
// (split_since: declared with split_pending)
static void split_submit(void) {
    static int every = -1, early = -1;
    if (every < 0) {
        const char *e = getenv("XCDE_SUBMIT_DRAWS");
        const char *e2 = getenv("XCDE_SUBMIT_EARLY");
        if (e) {
            every = atoi(e);
            early = every;
        } else {
            early = e2 ? atoi(e2) : 400;  // 1 early kick per frame to wake GPU immediately
            every = 2000;                 // then hold the rest of the frame to avoid extra bubbles
        }
    }
    if (!every) return;
    // [XCDE] submission on demand (XCDE_SUBMIT_STARVE=<draws>, default 128, 0 = off): when no more than
    // XCDE_SUBMIT_DEPTH (default 1) submissions are still running - the GPU works on the last one with nothing queued
    // behind it - and at least that many draws wait here, hand them over at the next pass boundary instead of holding
    // them until the threshold. XCDE_FRAME_TL in Banquet Hall (4K, RX 6900 XT): the GPU ran the 400-draw early kick in
    // ~1 ms, then sat idle ~1 ms while the worker translated the frame's other ~1,100 draws for one submission; with
    // this ~7.6 submissions a frame, GPU idle 1.35 -> 0.4 ms a frame, 159 -> 178 fps. (Each submission costs the GPU
    // ~0.04 ms - the full barrier and the driver's flush at its start - so depth 0 (only once idle) gained less: 174.)
    static int starve = -1, depth = 1;
    if (starve < 0) {
        const char *e = getenv("XCDE_SUBMIT_STARVE");
        starve = e ? atoi(e) : 512;
        e = getenv("XCDE_SUBMIT_DEPTH");
        if (e) depth = atoi(e);
    }
    static uint64_t kick_frame = ~0ull;
    uint64_t fr = renderer_present_count();
    uint32_t thresh = (kick_frame != fr && early > 0) ? (uint32_t)early : (uint32_t)every;
    // (XCDE_SUBMIT_FORCE=<draws>, default 0 = off: a starved GPU whose pending submission waits that many more draws
    // for a pass boundary gets one - a pass break, as the game's own breaks: its attachments are stored and loaded
    // again. With XCDE_CPU_WRITERS=1 the character G-buffer is no longer broken by the writers' passes, and 64 took it
    // from 164 to 171 fps; without them the game's own breaks come often enough and 64 cost ~1 fps: 177.9 -> 176.6.)
    static int force = -1;
    static uint32_t pending_at;
    if (force < 0) {
        const char *e = getenv("XCDE_SUBMIT_FORCE");
        force = e ? atoi(e) : 0;
    }
    if (++split_since < thresh) {
        if (starve > 0 && !split_pending && split_since >= (uint32_t)starve && !(split_since & 15) &&
            vk_completed_seq() + (uint64_t)depth >= submit_seq) {
            split_pending = true;
            pending_at = split_since;
            kick_frame = fr;
            stat_starve_submits++;
        } else if (force > 0 && split_pending && in_pass && split_since - pending_at >= (uint32_t)force &&
                   vk_completed_seq() + (uint64_t)depth >= submit_seq) {
            st.rt_dirty = true;  // (the next draw begins a new pass: begin_pass submits there)
            pending_at = split_since;
        }
        return;
    }
    kick_frame = fr;
    // at the next pass boundary (no extra pass break: each break stores and reloads every attachment); a run of
    // draws with no boundary for 4x as long is split right here as before
    if (split_since < 4u * thresh) { split_pending = true; return; }
    split_since = 0;
    split_pending = false;
    renderer_submit();
}

// [XCDE] T-CLIFF-BATCH: gather only the command pattern observed in the cliff
// census. No sorting, shader rewrite, uniform cache or wider visibility scope.
static bool cliff_feedback_stable(int stage, const ShaderTexture *tex, NvnTexture *t, Prog *pr) {
    static int cache = -1;
    if (cache < 0) {
        const char *e = getenv("XCDE_FEEDBACK_CACHE");
        cache = (!e || atoi(e) != 0) && !getenv("LARECOMP_NO_SNAPSHOT_REUSE") && !getenv("LARECOMP_NO_FEEDBACK");
    }
    if (!cache || stage != 1 || t == st.rt.depth || tex->type != TEXTYPE_2D ||
        t->levels > 1 || t->depth > 1 || !feedback_identity_view(stage, tex, t)) return false;
    bool writes = false, bound = false;
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i] == t && ((pr->fi->out_mask & st.channel_mask) >> (i * 4) & 15)) writes = true;
    for (int i = 0; i < nfeedback; i++) if (feedback_tex[i] == t && feedback_view[i]) bound = true;
    if (!writes || !bound) return false;
    // As in resolve_feedback, queued pixels/resizes must be handled BEFORE the
    // stamp check. This does not extend the existing snapshot's visibility scope.
    TexBackend *src = vk_tex(t, true);
    if (!src) return false;
    uint64_t frame = renderer_present_count();
    for (int i = 0; i < nsnaps; i++) {
        Snap *s = &snaps[i];
        if (s->key != t || !s->copy.image || s->copy.image == src->image || s->region_only ||
            s->visibility != feedback_visibility || s->frame != frame ||
            s->source_image != src->image || s->copy.format != src->format) continue;
        VkExtent2D extent = feedback_extent(pr, stage, (int)(tex - pr->fi->tex), t, src, s, true, frame);
        return s->copy.width == extent.width && s->copy.height == extent.height;
    }
    return false;
}
static uint32_t nvn_attrib_byte_width(uint32_t fmt) {
    switch (fmt) {
    case 0x01: case 0x02: case 0x03: case 0x04: case 0x51: return 1;
    case 0x05: case 0x06: case 0x07: case 0x08: case 0x09:
    case 0x0D: case 0x0E: case 0x0F: case 0x10: return 2;
    case 0x19: case 0x1A: case 0x1B: case 0x1C: return 3;
    case 0x0A: case 0x0B: case 0x0C:
    case 0x11: case 0x12: case 0x13: case 0x14: case 0x15:
    case 0x25: case 0x26: case 0x27: case 0x28:
    case 0x3D: case 0x69: case 0x3F: case 0x40: return 4;
    case 0x1D: case 0x1E: case 0x1F: case 0x20: case 0x21: return 6;
    case 0x16: case 0x17: case 0x18:
    case 0x29: case 0x2A: case 0x2B: case 0x2C: case 0x2D: return 8;
    case 0x22: case 0x23: case 0x24: return 12;
    case 0x2E: case 0x2F: case 0x30: return 16;
    default: return 0;
    }
}
static bool foliage_draw_program(void) {
    if (!st.program) return false;
    switch (st.program->stages[0].code_hash) {
    case UINT64_C(0x3999c9b97be1b9bd):
    case UINT64_C(0x28a1f7dce965ef1e):
    case UINT64_C(0x2958029a97d16d30):
    case UINT64_C(0xcd7868e8522b06e2):
    case UINT64_C(0x7e26da1c71769b93):
        return true;
    default:
        return false;
    }
}

static VkCliffBatch cliff_batch_try(CmdRec *r, Prog *pr) {
    VkCliffBatch none = {.draws = 1};
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("XCDE_CLIFF_BATCH");
        on = !e ? 1 : !strcmp(e, "cliff") ? 2 : atoi(e);
    }
    if (!on || (on == 2 && !pr->cliff_candidate)) return none;
    if (g_debug_frame || g_gpuprof_frame || ck_on() || st.xfb_on || st.raster_discard ||
        st.nstream < 2 || st.nstream > 16 || st.prim_restart ||
        r->x[0] != 4 || r->x[5] || !r->x[6] || (!st.rt.ncolor && !st.rt.depth) ||
        !pr->vi || pr->vi->uses_iid || (pr->fi && pr->fi->uses_iid) || pr->gi ||
        pr->vi->uses_gmem || (pr->fi && pr->fi->uses_gmem) || (pr->fi && pr->fi->writes_depth) || pr->has_images)
        return none;
    if (r->x[2] > opaque_batch_index_limit((uint32_t)r->x[0], pr)) return none;
    uint32_t inst_stream = UINT32_MAX, stride = 0;
    for (int i = 0; i < 32; i++) {
        if (!(pr->vi->attr_mask & (1u << i))) continue;
        if (i >= st.nattrib) return none;
        uint32_t a = st.attrib[i], stream = (a >> 8) & 31;
        if (stream >= (uint32_t)st.nstream) return none;
        uint32_t div = st.stream[stream][1];
        if (div > 1) return none;
        if (div == 1) {
            if (inst_stream == UINT32_MAX) {
                inst_stream = stream;
                stride = st.stream[stream][0];
                if (!stride) return none;
            } else if (inst_stream != stream) {
                return none;
            }
            uint32_t fmt = a & 255, width = nvn_attrib_byte_width(fmt);
            if (!width || width > stride || (a >> 13) > stride - width) return none;
        }
    }
    if (inst_stream == UINT32_MAX) return none;
    if (st.vbuf[inst_stream].addr < HEAP_BASE || st.vbuf[inst_stream].addr - HEAP_BASE >= HEAP_MAX ||
        st.vbuf[inst_stream].size > HEAP_MAX - (st.vbuf[inst_stream].addr - HEAP_BASE)) return none;
    VkCliffRange first = {st.vbuf[inst_stream].addr, st.vbuf[inst_stream].size};
    if (nxsh) {
        XfbShadow *sh = xsh_find(first.addr, first.size);
        if (sh && first.size > sh->base + sh->size - first.addr) first.size = sh->base + sh->size - first.addr;
    }
    VkCliffRange bindings[16];
    static int foliage_batching = -1;
    if (foliage_batching < 0) {
        const char *setting = getenv("XCDE_FOLIAGE_BATCH");
        foliage_batching = !setting || strcmp(setting, "0") != 0;
    }
    bool foliage = foliage_batching && foliage_draw_program();
    if (foliage)
        for (int i = 0; i < st.nstream; ++i)
            bindings[i] = (VkCliffRange){st.vbuf[i].addr, st.vbuf[i].size};
    VkCliffBatch batch = vk_inst_batch_scan_state(r, first, st.stream, (uint32_t)st.nstream,
                                                inst_stream, 512, foliage ? bindings : NULL,
                                                foliage ? (uint64_t)(uintptr_t)st.program : 0);
    if (batch.draws < 2) return none;
    // Live feedback reads stay per-draw. Only the already resolved, visibility-
    // scoped colour snapshot can remain constant across a group.
    for (int stage = 0; stage < 2; stage++) {
        ShaderInfo *si = stage ? pr->fi : pr->vi;
        if (!si) continue;
        for (int i = 0; i < si->ntex; i++) {
            if (si->tex[i].is_image || si->tex[i].bindless) return none;
            NvnTexture *t = shader_texture_object(stage, &si->tex[i]);
            if (!t) continue;
            if (naliases && alias_read(t) != t) return none;
            if (is_attachment(t)) {
                if (!cliff_feedback_stable(stage, &si->tex[i], t, pr)) return none;
                continue;
            }
            uint64_t tsize = tegra_total_size(&t->layout);
            if (!tsize) return none;
            for (int j = -1; j < st.rt.ncolor; j++) {
                NvnTexture *rt = j < 0 ? st.rt.depth : st.rt.color[j];
                if (!rt) continue;
                if (t == rt || t->addr == rt->addr) return none;
                uint64_t rsize = tegra_total_size(&rt->layout);
                if (!rsize || (t->addr < rt->addr ? rt->addr - t->addr < tsize : t->addr - rt->addr < rsize)) return none;
                TexBackend *tb = t->backend, *rb = rt->backend;
                if (tb && rb && tb->image && tb->image == rb->image) return none;
            }
        }
    }
    return batch;
}

static void bind_program(const CmdRec *r) {
    NvnProgram *np = (NvnProgram *)(uintptr_t)r->x[0];
    bool chg = st.program != np;
    if (__builtin_expect(bc_on(), 0)) bc_note_cmd(!chg);
    if (chg) { st.program = np; st.skey_gen = ++g_skey_gen; }
}

static void bind_blend(const CmdRec *r) {
    const uint8_t *b = r->extra;
    uint8_t *dst = st.blend[b[0] & 7];
    bool chg = memcmp(dst, b, 8) != 0;
    if (__builtin_expect(bc_on(), 0)) bc_note_cmd(!chg);
    if (chg) { memcpy(dst, b, 8); if (!g_vk.eds3) st.pipe_gen = ++g_pipe_gen; else st.eds3_gen = ++g_eds3_gen; }
}

static void bind_textures(const CmdRec *r) {
    if (r->x[0] < 6) {
        uint32_t stage = (uint32_t)r->x[0];
        uint32_t bm = st.tex_bound_mask[stage];
        bool can_inc = st.tpool && !st.tex_uint_dirty[stage];
        uint32_t um = can_inc ? st.tex_uint_mask[stage] : 0;
        NvnTexEntry *entries = can_inc ? (NvnTexEntry *)st.tpool->entries : NULL;
        uint32_t tcount = can_inc ? (uint32_t)st.tpool->count : 0;
        bool changed = false;
        for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 32; i++) {
            uint64_t h;
            memcpy(&h, r->extra + i * 8, 8);
            uint32_t u = (uint32_t)(r->x[1] + i);
            if (st.tex[stage][u] == h) continue;
            st.tex[stage][u] = h;
            changed = true;
            uint32_t bit = 1u << u;
            if (h) bm |= bit; else bm &= ~bit;
            if (can_inc) {
                uint32_t tic = (uint32_t)(h & 0xFFFFFu);
                if (h && tic < tcount && tex_entry_uint(&entries[tic])) um |= bit; else um &= ~bit;
            }
        }
        if (changed && stage < 2) { g_stage_desc_gen[stage]++; g_stage_tex_gen[stage]++; }
        st.tex_bound_mask[stage] = bm;
        if (can_inc) {
            if (um != st.tex_uint_mask[stage]) {
                st.tex_uint_mask[stage] = um;
                st.skey_gen = ++g_skey_gen;
            }
        } else {
            st.tex_uint_dirty[stage] = 1;
            st.skey_gen = ++g_skey_gen;
        }
    }
}

// Apply binding changes that the draw scan absorbed. Keep the final guest
// state for later draws, including when the batch ends before a split.
static void mdi_replay_state(const CmdRec *first) {
    const uint8_t *cursor = (const uint8_t *)first + first->size;
    const uint8_t *end = (const uint8_t *)mdi_batch_pending.next;
    while (cursor < end) {
        const CmdRec *record = (const CmdRec *)cursor;
        switch (record->op) {
        case CMD_BIND_PROGRAM:
            {
                const NvnProgram *candidate = (const NvnProgram *)(uintptr_t)record->x[0];
                equivalent_programs += st.program != candidate && mdi_same_program(st.program, candidate);
            }
            bind_program(record);
            break;
        case CMD_BIND_BLEND: bind_blend(record); break;
        case CMD_BIND_TEXTURES: bind_textures(record); break;
        default: cursor += record->size; continue;
        }
        g_fast_gen++;
        op_counts[record->op]++;
        cursor += record->size;
    }
}

static void exec_list(uint64_t handle, int depth) {
    // [XCDE] XCDE_SKIP_GPU_UNTIL=<frame>: hoist out of the per-command loop.
    static uint64_t until = ~0ull - 1;
    if (__builtin_expect(until == ~0ull - 1, 0))
        until = getenv("XCDE_SKIP_GPU_UNTIL") ? strtoull(getenv("XCDE_SKIP_GPU_UNTIL"), NULL, 10) : 0;
    bool skip_gpu = __builtin_expect(until != 0, 0) && renderer_present_count() < until;
    uint64_t p = handle;
    for (int guard = 0; guard < 10000000; guard++) {
        CmdRec *r = (CmdRec *)(uintptr_t)p;
        void *x = r->extra;
        if (__builtin_expect(prof != 0, 0) && r->op < CMD_COUNT) op_counts[r->op]++;
        if (__builtin_expect(skip_gpu, 0)) {
            switch (r->op) {
            case CMD_CLEAR_COLOR: case CMD_CLEAR_TEXTURE: case CMD_CLEAR_DEPTH_STENCIL: case CMD_DISPATCH:
            case CMD_DRAW_ARRAYS: case CMD_DRAW_ELEMENTS: case CMD_COPY_TEXTURE_TO_TEXTURE: case CMD_DOWNSAMPLE:
            case CMD_COPY_BUFFER_TO_TEXTURE: case CMD_COPY_TEXTURE_TO_BUFFER:
                p += r->size;
                continue;
            default: break;
            }
        }
        if (r->op != CMD_BIND_VERTEX_BUFFERS && r->op != CMD_DRAW_ELEMENTS && r->op != CMD_DRAW_ARRAYS &&
            r->op != CMD_JUMP && r->op != CMD_END) g_fast_gen++;
        switch (r->op) {
        case CMD_END: return;
        case CMD_JUMP: p = r->x[0]; continue;
        case CMD_CALL: {
            const uint64_t *h = x;
            for (uint64_t i = 0; i < r->x[0] && depth < 8; i++) exec_list(h[i], depth + 1);
            break;
        }
        case CMD_BIND_PROGRAM: bind_program(r); break;
        case CMD_BIND_BLEND: bind_blend(r); break;
        case CMD_BIND_CHANNEL_MASK: {
            uint32_t cm; memcpy(&cm, x, 4);
            bool chg = st.channel_mask != cm;
            if (__builtin_expect(bc_on(), 0)) bc_note_cmd(!chg);
            if (chg) { st.channel_mask = cm; if (!g_vk.eds3) st.pipe_gen = ++g_pipe_gen; else st.eds3_gen = ++g_eds3_gen; }
            break;
        }
        case CMD_BIND_COLOR: {
            bool chg = memcmp(st.color_state, x, 4) != 0;
            if (__builtin_expect(bc_on(), 0)) bc_note_cmd(!chg);
            if (chg) {
                uint8_t prev0 = st.color_state[0], prev1 = st.color_state[1], prev2 = st.color_state[2];
                memcpy(st.color_state, x, 4);
                if (st.color_state[2] != prev2) st.skey_gen = ++g_skey_gen;
                if (!g_vk.eds3 || st.color_state[1] != prev1) st.pipe_gen = ++g_pipe_gen;
                if (g_vk.eds3 && st.color_state[0] != prev0) st.eds3_gen = ++g_eds3_gen;
            }
            break;
        }
        case CMD_BIND_DEPTH_STENCIL: {
            bool chg = memcmp(st.ds, x, 8) != 0;
            if (__builtin_expect(bc_on(), 0)) bc_note_cmd(!chg);
            if (chg) { memcpy(st.ds, x, 8); st.dyn_gen = ++g_dyn_gen; }
            break;
        }
        case CMD_BIND_MULTISAMPLE: {
            bool chg = memcmp(st.ms, x, 0x18) != 0;
            if (__builtin_expect(bc_on(), 0)) bc_note_cmd(!chg);
            if (chg) { memcpy(st.ms, x, 0x18); st.pipe_gen = ++g_pipe_gen; }
            break;
        }
        case CMD_BIND_POLYGON: {
            bool chg = memcmp(st.poly, x, 4) != 0;
            if (__builtin_expect(bc_on(), 0)) bc_note_cmd(!chg);
            if (chg) {
                uint8_t prev2 = st.poly[2];
                memcpy(st.poly, x, 4);
                if (!g_vk.eds3) st.pipe_gen = ++g_pipe_gen;
                else if (st.poly[2] != prev2) st.eds3_gen = ++g_eds3_gen;
                st.dyn_gen = ++g_dyn_gen;
            }
            break;
        }
        case CMD_BIND_VERTEX_ATTRIB: {
            int na = (int)r->x[0] > 32 ? 32 : (int)r->x[0];
            bool chg = st.nattrib != na || (na && memcmp(st.attrib, x, (size_t)na * 4) != 0);
            if (__builtin_expect(bc_on(), 0)) bc_note_cmd(!chg);
            if (chg) {
                st.nattrib = na;
                if (na) memcpy(st.attrib, x, (size_t)na * 4);
                st.skey_gen = ++g_skey_gen;
                st.pipe_gen = ++g_pipe_gen;
            }
            break;
        }
        case CMD_BIND_VERTEX_STREAM: {
            int ns = (int)r->x[0] > 16 ? 16 : (int)r->x[0];
            bool chg = st.nstream != ns || (ns && memcmp(st.stream, x, (size_t)ns * 8) != 0);
            if (__builtin_expect(bc_on(), 0)) bc_note_cmd(!chg);
            if (chg) {
                st.nstream = ns;
                if (ns) memcpy(st.stream, x, (size_t)ns * 8);
                st.pipe_gen = ++g_pipe_gen;
            }
            break;
        }
        case CMD_BIND_VERTEX_BUFFERS:
            if (r->x[0] < 16 && r->x[1]) {
                uint64_t cnt = r->x[1];
                if (__builtin_expect(bc_on(), 0)) {
                    uint64_t c2 = r->x[0] + cnt > 16 ? 16 - r->x[0] : cnt;
                    bc_note_cmd(memcmp(&st.vbuf[r->x[0]], x, c2 * 16) == 0);
                }
                if (__builtin_expect(cnt == 1, 1)) st.vbuf[r->x[0]] = *(const Range *)x;
                else {
                    if (r->x[0] + cnt > 16) cnt = 16 - r->x[0];
                    memcpy(&st.vbuf[r->x[0]], x, cnt * 16);
                }
            }
            break;
        case CMD_BIND_UNIFORM_BUFFERS:
            if (r->x[0] < 6 && r->x[1] < 18 && r->x[2]) {
                uint64_t cnt = r->x[2];
                if (__builtin_expect(cnt == 1, 1)) {
                    const Range nv = *(const Range *)x;
                    Range *dst = &st.ubuf[r->x[0]][r->x[1]];
                    bool chg = dst->addr != nv.addr || dst->size != nv.size;
                    if (__builtin_expect(bc_on(), 0)) bc_note_cmd(!chg);
                    if (chg) { *dst = nv; if (r->x[0] < 2) g_stage_desc_gen[r->x[0]]++; }
                } else {
                    if (r->x[1] + cnt > 18) cnt = 18 - r->x[1];
                    bool chg = memcmp(&st.ubuf[r->x[0]][r->x[1]], x, cnt * 16) != 0;
                    if (__builtin_expect(bc_on(), 0)) bc_note_cmd(!chg);
                    if (chg) { memcpy(&st.ubuf[r->x[0]][r->x[1]], x, cnt * 16); if (r->x[0] < 2) g_stage_desc_gen[r->x[0]]++; }
                }
            }
            break;
        case CMD_BIND_STORAGE_BUFFERS:
            if (r->x[0] < 6 && r->x[1] < 16 && r->x[2]) {
                uint64_t cnt = r->x[2];
                if (__builtin_expect(cnt == 1, 1)) {
                    const Range nv = *(const Range *)x;
                    Range *dst = &st.sbuf[r->x[0]][r->x[1]];
                    if (dst->addr != nv.addr || dst->size != nv.size) {
                        *dst = nv;
                        if (r->x[0] < 2) { g_stage_desc_gen[r->x[0]]++; g_stage_sbuf_gen[r->x[0]]++; }
                    }
                } else {
                    if (r->x[1] + cnt > 16) cnt = 16 - r->x[1];
                    if (memcmp(&st.sbuf[r->x[0]][r->x[1]], x, cnt * 16) != 0) {
                        memcpy(&st.sbuf[r->x[0]][r->x[1]], x, cnt * 16);
                        if (r->x[0] < 2) { g_stage_desc_gen[r->x[0]]++; g_stage_sbuf_gen[r->x[0]]++; }
                    }
                }
            }
            break;
        case CMD_BIND_TEXTURES: bind_textures(r); break;
        case CMD_BIND_IMAGES: {
            bool chg = false;
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 8 && r->x[0] < 6; i++) {
                uint64_t h;
                memcpy(&h, (uint8_t *)x + i * 8, 8);
                if (st.img[r->x[0]][r->x[1] + i] != h) { st.img[r->x[0]][r->x[1] + i] = h; chg = true; }
            }
            if (chg && r->x[0] < 2) { g_stage_desc_gen[r->x[0]]++; g_stage_tex_gen[r->x[0]]++; }
            break;
        }
        case CMD_SET_TEXTURE_POOL: {
            NvnDescPool *tp = (NvnDescPool *)(uintptr_t)r->x[0];
            if (st.tpool != tp) {
                st.tpool = tp;
                memset(st.tex_uint_dirty, 1, sizeof st.tex_uint_dirty);
                st.skey_gen = ++g_skey_gen;
                g_stage_desc_gen[0]++; g_stage_desc_gen[1]++;
                g_stage_tex_gen[0]++; g_stage_tex_gen[1]++;
            }
            break;
        }
        case CMD_SET_SAMPLER_POOL: {
            NvnDescPool *sp = (NvnDescPool *)(uintptr_t)r->x[0];
            if (st.spool != sp) { st.spool = sp; g_stage_desc_gen[0]++; g_stage_desc_gen[1]++; }
            break;
        }
        case CMD_SET_RENDER_TARGETS: {
            const struct { uint64_t tex[8]; NvnTextureView views[8]; uint8_t has_view[8]; uint64_t depth;
                           NvnTextureView dview; uint8_t has_dview; } *rt = x;
            RtState prev = st.rt;  // the same targets again: keep the pass (a restart = full barrier + reload)
            memset(&st.rt, 0, sizeof st.rt);
            st.rt.ncolor = (int)r->x[0] > 8 ? 8 : (int)r->x[0];
            for (int i = 0; i < st.rt.ncolor; i++) {
                st.rt.color[i] = (NvnTexture *)(uintptr_t)rt->tex[i];
                st.rt.cview[i] = rt->views[i];
                st.rt.has_cview[i] = rt->has_view[i];
            }
            st.rt.depth = (NvnTexture *)(uintptr_t)rt->depth;
            st.rt.dview = rt->dview;
            st.rt.has_dview = rt->has_dview;
            static int always = -1, subset_on = -1;
            if (always < 0) always = getenv("LARECOMP_VK_PASS_RESTART") != NULL;
            if (subset_on < 0) { const char *e = getenv("XCDE_SUBSET_PASS"); subset_on = !(e && atoi(e) == 0); }
            if (always || memcmp(&prev, &st.rt, sizeof prev)) {
                if (pending_clear.color_mask || pending_clear.depth || pending_clear.stencil) {
                    RtState next = st.rt;
                    st.rt = prev;
                    flush_pending_clear();
                    st.rt = next;
                }
                bool keep_pass = false;
                if (subset_on && !always && in_pass && !st.rt_dirty) {
                    // [XCDE] Subset RT continuation: if st.rt binds a subset of the currently open pass's
                    // attachments (e.g. G-buffer switching 5 -> 3 -> 2 -> 5 or 0 color + same depth), keep
                    // the pass open and mask unbound color slots via k.write_mask[i] = 0.
                    bool ok = true;
                    if (st.rt.depth) {
                        if (st.rt.depth != open_rt.depth || st.rt.has_dview != open_rt.has_dview ||
                            (st.rt.has_dview && memcmp(&st.rt.dview, &open_rt.dview, sizeof st.rt.dview) != 0))
                            ok = false;
                    }
                    if (ok && open_rt.ncolor && open_rt.color[0] && renderer_texture_presented(open_rt.color[0]) &&
                        (!st.rt.ncolor || st.rt.color[0] != open_rt.color[0]))
                        ok = false;
                    for (int i = 0; ok && i < st.rt.ncolor; i++) {
                        if (!st.rt.color[i]) continue;
                        if (i >= (int)pass_ncolor || i >= open_rt.ncolor || st.rt.color[i] != open_rt.color[i] ||
                            st.rt.has_cview[i] != open_rt.has_cview[i] ||
                            (st.rt.has_cview[i] && memcmp(&st.rt.cview[i], &open_rt.cview[i], sizeof st.rt.cview[i]) != 0))
                            ok = false;
                    }
                    if (ok && (st.rt.ncolor > 0 || st.rt.depth != NULL)) {
                        // Ensure guest dimensions & scale match the open pass
                        NvnTexture *ref = NULL;
                        for (int i = 0; i < st.rt.ncolor && !ref; i++) if (st.rt.color[i]) ref = st.rt.color[i];
                        if (!ref) ref = st.rt.depth;
                        if (ref) {
                            float rsx, rsy;
                            renderer_texture_scale(ref, &rsx, &rsy);
                            if (rsx != pass_sx || rsy != pass_sy) ok = false;
                        }
                        if (ok) keep_pass = true;
                    }
                }
                if (keep_pass) {
                    if (prev.depth != st.rt.depth) st.dyn_gen = ++g_dyn_gen;
                    stat_subset_kept++;
                } else {
                    st.rt_dirty = true;
                }
                st.skey_gen = ++g_skey_gen;
                st.pipe_gen = ++g_pipe_gen;
            }
            break;
        }
        case CMD_SET_VIEWPORTS:
            if (__builtin_expect(r->x[1] == 1 && r->x[0] < 16, 1)) memcpy(st.viewport[r->x[0]], x, 16);
            else for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.viewport[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_SET_SCISSORS:
            if (__builtin_expect(r->x[1] == 1 && r->x[0] < 16, 1)) memcpy(st.scissor[r->x[0]], x, 16);
            else for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.scissor[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_SET_DEPTH_RANGES:
            if (__builtin_expect(r->x[1] == 1 && r->x[0] < 16, 1)) memcpy(st.depth_range[r->x[0]], x, 8);
            else for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.depth_range[r->x[0] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_SET_BLEND_COLOR:
            if (memcmp(st.blend_color, x, 16) != 0) { memcpy(st.blend_color, x, 16); st.dyn_gen = ++g_dyn_gen; }
            break;
        case CMD_SET_ALPHA_REF: st.alpha_ref = r->f[0]; st.skey_gen = ++g_skey_gen; break;
        case CMD_SET_STENCIL: {
            int face = (int)r->x[0];
            for (int f = 0; f < 2; f++) {
                if (!(face & (1 << f))) continue;
                if (r->x[6] == 0) st.stencil_ref[f] = (uint32_t)r->x[1];
                else if (r->x[6] == 1) st.stencil_mask[f] = (uint32_t)r->x[1];
                else st.stencil_vmask[f] = (uint32_t)r->x[1];
            }
            st.dyn_gen = ++g_dyn_gen;
            break;
        }
        case CMD_SET_POLYGON_OFFSET:
            if (memcmp(st.poly_offset, r->f, sizeof st.poly_offset) != 0) { memcpy(st.poly_offset, r->f, sizeof st.poly_offset); st.dyn_gen = ++g_dyn_gen; }
            break;
        case CMD_SET_PRIMITIVE_RESTART: {
            bool pr_on = r->x[0] != 0;
            if (st.prim_restart != pr_on) { st.prim_restart = pr_on; st.dyn_gen = ++g_dyn_gen; }
            st.restart_index = (uint32_t)r->x[1];
            break;
        }

        case CMD_BIND_XFB_BUFFERS: {  // [XCDE] T134 (first, count, NVNbufferRange[count])
            const uint64_t *rg = (const uint64_t *)r->extra;
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 4; i++) { st.xfb_buf[r->x[0] + i].addr = rg[2 * i]; st.xfb_buf[r->x[0] + i].size = rg[2 * i + 1]; }
            break;
        }
        // [XCDE] T136: Begin/Pause/Resume/End(cmd, control buffer). The control buffer holds the capture's write
        // position: Pause stores it there, Resume continues from it, Begin starts at 0. One counter for all sessions
        // (the old code) resumed a paused capture where the *last* capture stopped.
        case CMD_BEGIN_XFB:
            st.xfb_on = true;
            st.skey_gen = ++g_skey_gen;
            if (!r->x[1]) st.xfb_written = 0;
            else {
                int k = xfb_ctrl_find(r->x[0]);
                if (k >= 0) st.xfb_written = xfb_ctrl[k].written;
            }
            if (g_debug_frame) LOG("[xfb] %s ctrl %llx -> offset %llu (buffer %llx)\n", r->x[1] ? "resume" : "begin", (unsigned long long)r->x[0],
                                   (unsigned long long)st.xfb_written, (unsigned long long)st.xfb_buf[0].addr);
            break;
        case CMD_END_XFB:
            st.xfb_on = false;
            st.skey_gen = ++g_skey_gen;
            if (r->x[1]) {
                int k = xfb_ctrl_find(r->x[0]);
                if (k < 0) { k = n_xfb_ctrl < 16 ? n_xfb_ctrl++ : (int)(xfb_ctrl_rr++ & 15); xfb_ctrl[k].ctrl = r->x[0]; }
                xfb_ctrl[k].written = st.xfb_written;
            }
            if (g_debug_frame) LOG("[xfb] %s ctrl %llx at offset %llu\n", r->x[1] ? "pause" : "end", (unsigned long long)r->x[0], (unsigned long long)st.xfb_written);
            break;
        case CMD_SET_RASTERIZER_DISCARD: st.raster_discard = (r->x[0] & 1) != 0; break;
        case CMD_RESET_COUNTER:  // [XCDE] T139 (counter type): a samples-passed count starts from zero here
            if ((uint32_t)r->x[0] == 1 && oq_enabled()) {
                VkCommandBuffer cb = vk_cmd();
                oq_end(cb);
                oq_counting = true;
                oq_skipped = false;
                oq_slot = cur_sub;
                oq_seq = subs[cur_sub].seq;
                oq_from = oq[cur_sub].n;
                if (in_pass) oq_begin(cb);
            }
            break;
        case CMD_BARRIER:
            if ((uint32_t)r->x[0]) feedback_visibility++;  // A visibility barrier alone does not change pixels.
            // [XCDE] T133: nvnCommandBufferBarrier(bits). XCDE computes skinning palettes on the GPU (vertex shaders of
            // point draws storing to memory) into one scratch range that each mesh's writer refills from index 0;
            // the barrier keeps a mesh's draw after its writer and before the next writer. Dropped, the draws
            // overlapped on the GPU: exploded hair and cloth, run-to-run differences (T124). The next draw starts a
            // new pass, which begins with a full barrier. (bits 0: the list-start marker of BeginRecording)
            if (g_debug_frame) LOG("[barrier] (pass %d) bits %#x in_pass %d\n", debug_pass_no, (unsigned)r->x[0], (int)in_pass);
            if (nochars_mode == 3 && renderer_present_count() == 9500) LOG("[nochars] b %#x\n", (unsigned)r->x[0]);
            if ((uint32_t)r->x[0]) {
                uint32_t bits = (uint32_t)r->x[0];
                if (prof) {
                    int bi = 0;
                    while (bi < bar_hist_n && bar_hist[bi].bits != bits) bi++;
                    if (bi == bar_hist_n && bar_hist_n < 16) {
                        bar_hist[bar_hist_n++] = (typeof(bar_hist[0])){bits, 0, 0, 0};
                    }
                    if (bi < bar_hist_n) {
                        bar_hist[bi].total++;
                        if (in_pass) bar_hist[bi].in_pass++;
                        if (!mem_wr) bar_hist[bi].no_memwr++;
                    }
                }
                static int bar_filter = -1;
                if (bar_filter < 0) { const char *e = getenv("XCDE_BARRIER_FILTER"); bar_filter = !e || atoi(e) != 0; }
                // [XCDE] T-SKIN-BARRIER: the game's barriers around a skinning writer (0x1 before it, 0x21 = order primitives
                // + invalidate shader caches after it) order the writer's GPU stores against the draws that read them.
                // When the writers since the last barrier ran on the CPU (T-CPU-WRITERS) and nothing on the GPU wrote guest
                // memory, there is nothing for it to order: the snapshots are written before the submission. The pass
                // stays open, so the character draws join the pass instead of one pass per mesh. XCDE_CW_BARRIER=0: off.
                static int skin_bar = -1;
                if (skin_bar < 0) { const char *e = getenv("XCDE_CW_BARRIER"); skin_bar = !e || atoi(e) != 0; }
                bool cpu_only = skin_bar && cw_since_barrier && (bits & ~0x21u) == 0 && mem_wr == 0;
                cw_since_barrier = false;
                if (!cpu_only && (!bar_filter || (bits & ~0x7u) != 0 || mem_wr != 0)) {
                    flush_pending_clear();
                    if (in_pass) { vk_end_pass(); st.rt_dirty = true; pass_untracked = !(mem_track_mode() & 2); }  // (T162: tracked)
                }
            }
            break;
        case CMD_CLEAR_COLOR: {
            int index = (int)r->x[0];
            snap_reason = "clear-color";
            snapshots_invalidate_target(index >= 0 && index < st.rt.ncolor ? st.rt.color[index] : NULL);
            if (getenv("LARECOMP_LOG_CLEARS") && index < st.rt.ncolor && st.rt.color[index])
                LOG("[cclear] frame %llu idx %d %ux%u f%#x mask %#x @%llx obj %p img %p sc %d %d %d %d\n", (unsigned long long)renderer_present_count(), index,
                    st.rt.color[index]->width, st.rt.color[index]->height, st.rt.color[index]->format, (uint32_t)r->x[2],
                    (unsigned long long)st.rt.color[index]->addr, (void *)st.rt.color[index],
                    st.rt.color[index]->backend ? (void *)((TexBackend *)st.rt.color[index]->backend)->image : NULL,
                    st.scissor[0][0], st.scissor[0][1], st.scissor[0][2], st.scissor[0][3]);
            if (ct_on() && index < st.rt.ncolor && st.rt.color[index])
                LOG("[ct] clear-color %p mask %#x sc %d %d %d %d\n", (void *)st.rt.color[index], (uint32_t)r->x[2], st.scissor[0][0], st.scissor[0][1],
                    st.scissor[0][2], st.scissor[0][3]);
            if (index < st.rt.ncolor && st.rt.color[index]) alias_before_write(st.rt.color[index], 0, "clear");
            if (index < st.rt.ncolor && st.rt.color[index]) clear(index, (int)r->x[5], x, (uint32_t)r->x[2], false, 0, false, 0, 0);
            break;
        }
        case CMD_CLEAR_TEXTURE: {
            // ClearTexture(cmd, texture, view, region, color, mask): a render-target clear of the texture alone (renderer.m)
            const struct { uint64_t tex; NvnTextureView view; uint8_t has_view; int32_t region[6]; float color[4]; } *ct = x;
            NvnTexture *t = (NvnTexture *)(uintptr_t)ct->tex;
            if (!t) break;
            if (g_debug_frame)
                LOG("[clear-tex] (pass %d) %llx %ux%u f%#x view %d region %d %d %d %d mask %#x color %08x %08x\n", debug_pass_no,
                    (unsigned long long)t->addr, t->width, t->height, t->format, ct->has_view, ct->region[0], ct->region[1], ct->region[3],
                    ct->region[4], (uint32_t)r->x[4], ((const uint32_t *)ct->color)[0], ((const uint32_t *)ct->color)[1]);
            snap_reason = "clear-texture"; snapshots_invalidate_target(t);
            alias_before_write(t, 0, "clear");
            flush_pending_clear();
            {
                uint32_t cmask = (uint32_t)r->x[4] ? (uint32_t)r->x[4] : 0xF;
                const int32_t *rg = ct->region;
                bool full_rg = rg[3] <= 0 || rg[4] <= 0 ||
                               (rg[0] <= 0 && rg[1] <= 0 && (int64_t)rg[0] + rg[3] >= (int64_t)t->width &&
                                (int64_t)rg[1] + rg[4] >= (int64_t)t->height);
                TexBackend *b = fast_clear_on() && !renderer_format_is_depth(t->format) && (cmask & 0xF) == 0xF && full_rg
                                    ? vk_tex(t, true) : NULL;
                bool same_fmt = b && (!ct->has_view || !(ct->view.setmask & 4) || vk_format(ct->view.format) == b->format);
                // Transfer clear cannot address individual volume slices;
                // array layer offsets/ranges also need the slice-aware path.
                if (b && same_fmt && b->base_type != VK_IMAGE_VIEW_TYPE_3D && rg[2] == 0 && rg[5] <= 1) {
                    vk_end_pass();
                    renderer_mark_gpu_owned(t);
                    (void)renderer_texture_first_write(t);
                    (void)renderer_texture_level_fresh(t);
                    (void)renderer_texture_frame_fresh(t);
                    VkCommandBuffer cb = vk_cmd();
                    if (b->w_epoch == pass_epoch || b->r_epoch == pass_epoch || !pass_dirty) {
                        VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                                               .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                               .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_MEMORY_READ_BIT,
                                               .dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                               .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT};
                        VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
                        vkCmdPipelineBarrier2(cb, &di);
                    }
                    VkClearColorValue val;
                    memcpy(&val, ct->color, 16);
                    uint32_t lv = ct->has_view && (ct->view.setmask & 1) ? ct->view.base_level : 0;
                    uint32_t ly = ct->has_view && (ct->view.setmask & 2) ? ct->view.min_layer : 0;
                    if (lv >= b->levels) lv = 0;
                    if (ly >= b->layers) ly = 0;
                    VkImageSubresourceRange sub = {VK_IMAGE_ASPECT_COLOR_BIT, lv, 1, ly, 1};
                    vk_tex_transition(cb, b, VK_IMAGE_LAYOUT_GENERAL);
                    vk_watch(b->image, "exec.c: clear-texture vkCmdClearColorImage");
                    vkCmdClearColorImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, &val, 1, &sub);
                    pass_dirty = true;
                    st.rt_dirty = true;
                    break;
                }
            }
            RtState saved = st.rt;
            int32_t sc[4];
            memcpy(sc, st.scissor[0], sizeof sc);
            vk_end_pass();
            memset(&st.rt, 0, sizeof st.rt);
            st.rt.ncolor = 1;
            st.rt.color[0] = t;
            if (ct->has_view) { st.rt.cview[0] = ct->view; st.rt.has_cview[0] = 1; }
            st.rt_dirty = true;
            const int32_t *rg = ct->region;
            if (rg[3] > 0 && rg[4] > 0) { st.scissor[0][0] = rg[0]; st.scissor[0][1] = rg[1]; st.scissor[0][2] = rg[3]; st.scissor[0][3] = rg[4]; }
            else { st.scissor[0][0] = st.scissor[0][1] = 0; st.scissor[0][2] = st.scissor[0][3] = 16384; }
            TexBackend *target = vk_tex(t, true);
            NvnTextureView *view = &st.rt.cview[0];
            uint32_t lv = ct->has_view && (view->setmask & 1) ? view->base_level : 0;
            if (lv >= target->levels) lv = target->levels - 1;
            uint32_t layers = target->base_type == VK_IMAGE_VIEW_TYPE_3D ? level_extent(target->depth, lv) : target->layers;
            uint32_t base = ct->has_view && (view->setmask & 2) ? view->min_layer : 0;
            uint32_t available = base < layers ? layers - base : 0;
            if (ct->has_view && (view->setmask & 2) && view->num_layers && available > view->num_layers)
                available = view->num_layers;
            int64_t first = rg[5] > 0 ? rg[2] : 0;
            int64_t last = first + (rg[5] > 0 ? rg[5] : 1);
            if (first < 0) first = 0;
            if (last > available) last = available;
            if (layers > 1 || base) {
                st.rt.has_cview[0] = 1;
                view->setmask |= 2;
                view->num_layers = 1;
            }
            for (int64_t layer = first; layer < last; layer++) {
                view->min_layer = base + (uint32_t)layer;
                st.rt_dirty = true;
                clear(0, (int)r->x[6], ct->color, (uint32_t)r->x[4] ? (uint32_t)r->x[4] : 0xF, false, 0, false, 0, 0);
                flush_pending_clear();
                vk_end_pass();
            }
            st.rt = saved;
            memcpy(st.scissor[0], sc, sizeof sc);
            st.rt_dirty = true;
            break;
        }
        case CMD_CLEAR_DEPTH_STENCIL:
            snap_reason = "clear-depth"; snapshots_invalidate_target(st.rt.depth);
            if (ct_on() && st.rt.depth)
                LOG("[ct] clear-depth %p d%d s%d sc %d %d %d %d\n", (void *)st.rt.depth, r->x[0] != 0, r->x[2] != 0, st.scissor[0][0],
                    st.scissor[0][1], st.scissor[0][2], st.scissor[0][3]);
            if (st.rt.depth && naliases) {  // (copy aliases: which aspects of the depth target this clear replaces whole)
                NvnTexture *d = st.rt.depth;
                bool whole = st.scissor[0][0] <= 0 && st.scissor[0][1] <= 0 && (int64_t)st.scissor[0][0] + st.scissor[0][2] >= (int64_t)d->width &&
                             (int64_t)st.scissor[0][1] + st.scissor[0][3] >= (int64_t)d->height &&
                             !(st.rt.has_dview && (((st.rt.dview.setmask & 1) && st.rt.dview.base_level) ||
                                                   ((st.rt.dview.setmask & 2) && st.rt.dview.min_layer)));
                const TexBackend *db = d->backend;
                whole = whole && db && db->layers == 1 && db->depth == 1 && db->levels == 1;
                float dsx = 0, dsy = 0;
                if (whole) renderer_texture_scale(d, &dsx, &dsy);
                if (whole && in_pass && !st.rt_dirty &&
                    (pass_w < db->width || pass_h < db->height || pass_sx != dsx || pass_sy != dsy)) whole = false;
                for (int i = 0; whole && i < st.rt.ncolor; i++) {
                    NvnTexture *color = st.rt.color[i];
                    if (!color) continue;
                    const TexBackend *cb = color->backend;
                    uint32_t lv = st.rt.has_cview[i] && (st.rt.cview[i].setmask & 1) ? st.rt.cview[i].base_level : 0;
                    // A render-area clear is clipped to the smallest physical mip.
                    if (!cb || lv >= cb->levels || level_extent(cb->width, lv) < db->width ||
                        level_extent(cb->height, lv) < db->height) { whole = false; break; }
                    // Scissor coordinates are scaled from the first color target.
                    float sx, sy;
                    renderer_texture_scale(color, &sx, &sy);
                    if (sx != dsx || sy != dsy || level_extent(color->width, lv) < d->width ||
                        level_extent(color->height, lv) < d->height) whole = false;
                }
                VkImageAspectFlags full = 0;
                if (whole && r->x[0] != 0) full |= VK_IMAGE_ASPECT_DEPTH_BIT;
                if (whole && renderer_format_has_stencil(d->format) && (r->x[2] & 0xFF) == 0xFF) full |= VK_IMAGE_ASPECT_STENCIL_BIT;
                if (!renderer_format_has_stencil(d->format)) full |= VK_IMAGE_ASPECT_STENCIL_BIT;
                if (ct_on())
                    LOG("[ct] alias clear %p full %#x (whole %d, x0 %llu x1 %#llx x2 %#llx, dview %d/%#x, ncolor %d)\n", (void *)d, full, whole,
                        (unsigned long long)r->x[0], (unsigned long long)r->x[1], (unsigned long long)r->x[2], st.rt.has_dview,
                        st.rt.dview.setmask, st.rt.ncolor);
                alias_before_write(d, full, "clear");
            }
            if (st.rt.depth) {
                bool has_stencil = renderer_format_has_stencil(st.rt.depth->format);
                clear(-1, 0, NULL, 0, r->x[0] != 0, r->f[0], has_stencil && r->x[2] != 0, (uint32_t)r->x[1], (uint32_t)r->x[2]);
            }
            break;
        case CMD_DISPATCH: flush_pending_clear(); dispatch_compute((uint32_t)r->x[0], (uint32_t)r->x[1], (uint32_t)r->x[2]); break;
        case CMD_DRAW_ARRAYS: draw(r, false); split_submit(); break;
        case CMD_DRAW_ELEMENTS: {
            uint64_t foliage_start = xcde_foliage_cpu_profile_enabled() && foliage_draw_program()
                ? xcde_foliage_cpu_stamp() : 0;
            draw(r, true);
            if (foliage_start) xcde_foliage_cpu_elapsed(FOLIAGE_CPU_VULKAN, foliage_start);
            if (cliff_batch_pending.draws > 1) {  // [XCDE] T-CLIFF-BATCH: the group's commands were executed as one draw
                uint32_t saved = cliff_batch_pending.draws - 1;
                st.vbuf[cliff_batch_pending.inst_stream] = (Range){cliff_batch_pending.last.addr, cliff_batch_pending.last.size};
                op_counts[CMD_BIND_VERTEX_BUFFERS] += cliff_batch_pending.vertex_binds;
                op_counts[CMD_BIND_VERTEX_STREAM] += cliff_batch_pending.stream_binds;
                op_counts[CMD_DRAW_ELEMENTS] += saved;
                cliff_batch_groups++;
                cliff_batch_saved += saved;
                split_since += saved;  // (retain the logical draw budget for bounded submission)
                split_submit();
                p = (uint64_t)(uintptr_t)cliff_batch_pending.next;
                continue;
            }
            if (mdi_batch_pending.draws > 1) {
                if (mdi_batch_pending.replay_state) mdi_replay_state(r);
                uint32_t saved = mdi_batch_pending.draws - 1;
                op_counts[CMD_DRAW_ELEMENTS] += saved;
                mdi_batch_groups++;
                mdi_batch_saved += saved;
                split_since += saved;
                split_submit();
                p = (uint64_t)(uintptr_t)mdi_batch_pending.next;
                continue;
            }
            split_submit();
            break;
        }
        case CMD_UPDATE_UNIFORM_BUFFER:
            watch_mem_note("inline uniform update", r->x[0] + r->x[2], r->x[3]);
            cw_ndone = 0;  // (T-SKIN-ONCE: a writer's inputs may have changed in place)
            if (r->x[3]) cw_invalidate_gpu_write(r->x[0] + r->x[2], r->x[0] + r->x[2] + r->x[3], 0);
            xsh_retire_overlaps(r->x[0] + r->x[2], r->x[3]);
            memcpy((void *)(uintptr_t)(r->x[0] + r->x[2]), x, r->x[3]);
            guest_copy_flush();  // (cbuf copies shared within the submission are stale now)
            g_stage_desc_gen[0]++; g_stage_desc_gen[1]++;
            break;
        case CMD_FENCE_SYNC: {
            static int fence_flush = -1;
            if (fence_flush < 0) fence_flush = getenv("LARECOMP_FENCE_FLUSH") ? 1 : 0;
            flush_pending_clear();
            if (fence_flush) renderer_flush();
            extern void nvn_sync_set_seq(uint64_t guest, uint64_t seq);
            if (r->x[1]) nvn_sync_set_seq(r->x[1], renderer_fence_seq());
            break;
        }
        case CMD_REPORT_COUNTER: {
            // The game times its GPU work with these (two per frame) and drops to 30 fps when that looks slow: the
            // host clock now, replaced by the GPU's time at this point once the submission is done (cq_resolve).
            uint64_t *out = (uint64_t *)(uintptr_t)r->x[1];
            uint32_t type = (uint32_t)r->x[0];
            static uint32_t seen;
            if (type < 32 && !(seen & (1u << type))) { seen |= 1u << type; LOG("[nvn] ReportCounter type %u\n", type); }
            int mode = vk_counter_mode();
            static uint64_t frame_seen = ~0ull, frame_ts;
            extern uint64_t vk_frame_counter(void);
            if (mode == 1 && vk_frame_counter() != frame_seen) { frame_seen = vk_frame_counter(); frame_ts = ns_to_gpu_ticks(diag_deterministic() ? kernel_vnow(0) : plat_now_ns()); }
            if (!out) break;
            out[0] = 0;
            if (type == 1) {  // [XCDE] T137 / T139: samples passed - "visible" until the queries are resolved (oq_resolve)
                out[0] = OQ_VISIBLE;
                out[1] = ns_to_gpu_ticks(diag_deterministic() ? kernel_vnow(0) : plat_now_ns());  // (not a frame-timing pair)
                if (oq_enabled()) {
                    // Supersede any stale pending report from an earlier submission targeting the same guest slot.
                    pthread_mutex_lock(&cq_lock);
                    for (int s = 0; s < SUBS; s++) {
                        if (s == cur_sub) continue;
                        for (uint32_t k = 0; k < oq[s].nrep; k++)
                            if (oq[s].rep[k].out == out) oq[s].rep[k].out = NULL;
                    }
                    pthread_mutex_unlock(&cq_lock);
                }
                if (oq_enabled() && oq_counting && oq_slot == cur_sub && oq_seq == subs[cur_sub].seq && !oq_skipped) {
                    VkCommandBuffer cb = vk_cmd();
                    bool reopen = oq_open >= 0;
                    oq_end(cb);  // (the segment so far counts; counting goes on in a new one)
                    OccQ *q = &oq[cur_sub];
                    pthread_mutex_lock(&cq_lock);
                    if (q->pool && q->nrep < OQ_REPORTS && q->n < OQ_MAX && oq_from < q->n)
                        q->rep[q->nrep++] = (OccRep){out, oq_from, q->n};
                    pthread_mutex_unlock(&cq_lock);
                    if (reopen) oq_begin(cb);
                }
                break;
            }
            out[1] = mode == 1 ? frame_ts : mode == 3 ? SDL_GetTicksNS() : ns_to_gpu_ticks(plat_now_ns());  // (3 legacy: ns, the old bug)
            static uint64_t *prev_out;  // (frame pacing: the pair's start)
            if (mode == 0 || mode == 2) out[1] = pace_end_counter(prev_out, out, out[1]);
            prev_out = out;
            {   // (test) LARECOMP_TEST_COUNTER_DELAY_MS=<ms>: stall the host after a frame's first counter - a slow CPU
                static double delay = -1;
                static uint64_t delayed_frame = ~0ull;
                if (delay < 0) delay = getenv("LARECOMP_TEST_COUNTER_DELAY_MS") ? atof(getenv("LARECOMP_TEST_COUNTER_DELAY_MS")) : 0;
                if (delay > 0 && vk_frame_counter() != delayed_frame) {
                    delayed_frame = vk_frame_counter();
                    SDL_DelayPrecise((Uint64)(delay * 1e6));
                }
            }
            if (mode == 2 && type == 0) {  // (type 0: timestamp)
                flush_pending_clear();
                VkCommandBuffer cb = vk_cmd();  // (first: may begin the buffer, which resets the slot's queries)
                CounterQ *q = &cq[cur_sub];
                pthread_mutex_lock(&cq_lock);
                if (q->pool && q->n < CQ_MAX) {
                    vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, q->pool, q->n);
                    q->out[q->n++] = out;
                }
                pthread_mutex_unlock(&cq_lock);
            }
            break;
        }
        case CMD_COPY_TEXTURE_TO_TEXTURE: { flush_pending_clear(); const TexRefRec *t = x; copy_texture(&t[0], &t[1], r->x[6]); break; }
        case CMD_DOWNSAMPLE: { flush_pending_clear(); const TexRefRec *t = x; copy_texture(&t[0], &t[1], 1); break; }
        case CMD_COPY_BUFFER_TO_TEXTURE:
            flush_pending_clear();
            copy_buffer_to_texture(r->x[0], x, r->x[CMD_COPY_ROW_STRIDE_ARG], r->x[CMD_COPY_IMAGE_STRIDE_ARG]);
            break;
        case CMD_COPY_TEXTURE_TO_BUFFER:
            flush_pending_clear();
            copy_texture_to_buffer(x, r->x[3], r->x[CMD_COPY_ROW_STRIDE_ARG], r->x[CMD_COPY_IMAGE_STRIDE_ARG]);
            break;
        case CMD_COPY_BUFFER_TO_BUFFER:
            flush_pending_clear();
            wait_why = "buffer -> buffer copy";
            renderer_flush();
            watch_mem_note("buffer copy", r->x[1], r->x[2]);
            cw_ndone = 0;
            if (r->x[2]) cw_invalidate_gpu_write(r->x[1], r->x[1] + r->x[2], 0);
            xsh_retire_overlaps(r->x[1], r->x[2]);
            plat_will_write(r->x[1], r->x[2]);
            memmove((void *)(uintptr_t)r->x[1], (void *)(uintptr_t)r->x[0], r->x[2]);
            guest_copy_flush();
            break;
        case CMD_CLEAR_BUFFER: {
            flush_pending_clear();
            wait_why = "buffer clear";
            renderer_flush();
            uint64_t dst = r->x[0], sz = r->x[1];
            uint32_t val = (uint32_t)r->x[2];
            if (dst && sz) {
                watch_mem_note("buffer clear", dst, sz);
                cw_ndone = 0;
                cw_invalidate_gpu_write(dst, dst + sz, 0);
                xsh_retire_overlaps(dst, sz);
                plat_will_write(dst, sz);
                uint32_t *p32 = (uint32_t *)(uintptr_t)dst;
                uint64_t nw = sz / 4;
                for (uint64_t i = 0; i < nw; i++) p32[i] = val;
                if (sz & 3) memcpy((uint8_t *)p32 + nw * 4, &val, (size_t)(sz & 3));
                guest_copy_flush();
            }
            break;
        }
        default: {  // [XCDE] commands this executor does not implement: say so (once per type) instead of dropping them silently
            static uint32_t told[4]; static uint64_t cnt[128];
            uint32_t id = (uint32_t)r->op;
            if (id < 128) {
                cnt[id]++;
                if (!(told[id >> 5] >> (id & 31) & 1)) { told[id >> 5] |= 1u << (id & 31); LOG("[vk] UNIMPLEMENTED command %u (first seen; counted below)\n", id); }
            }
            break;
        }
        }
        p += r->size;
    }
}

// ---- [XCDE] perf: async render worker. The game's render thread built its command lists AND ran this whole backend
// (translation to Vulkan, ~3-11 ms a frame) on one core: in heavy views at 4K that thread took ~19 ms a frame while
// the GPU needed 13. Now QueueSubmitCommands / FenceSync / PresentTexture / TextureFinalize only queue a job and a
// worker thread runs them in order, so the game builds the next frame while the worker translates this one. The
// command lists live in the game's command memory, which it reuses only after waiting on its fences: a sync's wait
// first waits for the worker to have run the job that set it (tickets; fences inside lists are found when the list is
// queued). At most 2 presents queued (the game can't run further ahead). Off in deterministic runs and with
// XCDE_ASYNC_RENDER=0.
typedef struct { int kind; uint64_t a, result_seq, tl; } RJob;  // (tl: XCDE_FRAME_TL game frame)
enum { RJ_EXEC, RJ_PRESENT, RJ_FENCE, RJ_DESTROY };
#define RQ_N 4096
static RJob rq[RQ_N];
static uint64_t rq_head, rq_tail, rq_done;  // jobs run / queued; ticket of a job = its index + 1
static int rq_presents;
static FastMutex rq_lock = FAST_MUTEX_INIT;
static FastCond rq_cv = FAST_COND_INIT, rq_done_cv = FAST_COND_INIT;
void backend_texture_destroyed(NvnTexture *t);
void backend_present(NvnTexture *t);

// [XCDE] T240: texture / sampler pool registrations in command order. The game registers a texture into a pool slot
// (often one a released texture left) right after submitting draws that still sample that slot's old texture: on the
// Switch the GPU has read them by then or reads them soon; the worker may be frames behind (a pipeline compile, a cold
// driver cache) and recorded those draws with the new texture - a face with another material's texture, black where a
// shader samples a cube / 3D unit that now holds a 2D texture. A registration is applied when the worker reaches the
// first job queued after it (pw_tag = jobs queued when it was made), so every list sees the pool as the game had it
// when that list was submitted. Without the worker: applied at once. XCDE_POOL_IMMEDIATE=1: the old behaviour.
typedef struct { uint64_t tag; void *dst; uint32_t n, kind; uint64_t data[16]; } PoolWrite;
static PoolWrite *pwq;
static size_t pwq_n, pwq_cap, pwq_done;  // (queued / applied; reset when all are applied)
static void pool_write_apply(const PoolWrite *w) {
    if (w->kind == 1) {  // a texture pool entry: the glitch watch's slot history
        NvnTexEntry *e = w->dst;
        NvnTexEntry v;
        memcpy(&v, w->data, sizeof v);
        v.prev_target = e->tex ? e->tex->target : 0xff;
        if (tex_entry_uint(e) != tex_entry_uint(&v)) atomic_store_explicit(&g_tex_uint_stale, true, memory_order_release);
        memcpy(e, &v, sizeof v);
    } else {
        memcpy(w->dst, w->data, w->n);
    }
}
static void pool_writes_until(uint64_t job) {  // (worker, rq_lock held) the writes made before job `job` was queued
    while (pwq_done < pwq_n && pwq[pwq_done].tag <= job) pool_write_apply(&pwq[pwq_done++]);
    if (pwq_done == pwq_n) pwq_n = pwq_done = 0;
}
bool backend_async(void);
void backend_pool_write(void *dst, const void *src, size_t n, int kind) {
    static int imm = -1;
    if (imm < 0) imm = getenv("XCDE_POOL_IMMEDIATE") != NULL;
    PoolWrite w = {.dst = dst, .n = (uint32_t)n, .kind = (uint32_t)kind};
    if (n > sizeof w.data) { memcpy(dst, src, n); return; }
    memcpy(w.data, src, n);
    if (imm || !backend_async()) { pool_write_apply(&w); return; }
    fast_mutex_lock(&rq_lock);
    w.tag = rq_tail;
    if (pwq_n == pwq_cap) {
        size_t cap = pwq_cap ? pwq_cap * 2 : 4096;
        PoolWrite *q = realloc(pwq, cap * sizeof *q);
        if (!q) { fast_mutex_unlock(&rq_lock); pool_write_apply(&w); return; }
        pwq = q; pwq_cap = cap;
    }
    pwq[pwq_n++] = w;
    fast_mutex_unlock(&rq_lock);
}

static void *rq_worker(void *arg) {
    (void)arg;
    plat_thread_name("vk-render");
    tl_rq_worker = true;
    for (;;) {
        fast_mutex_lock(&rq_lock);
        while (rq_head == rq_tail) {
            uint64_t t0 = plat_now_ns();
            fast_cond_wait(&rq_cv, &rq_lock);
            g_blocked_ns += plat_now_ns() - t0;  // (idle, not busy: vk_pace_frame measures this thread's frames)
        }
        RJob j = rq[rq_head % RQ_N];
        pool_writes_until(rq_head);
        fast_mutex_unlock(&rq_lock);
        static const char *const kind_name[] = {"recording a command list", "presenting", "setting a fence", "freeing a texture"};
        vk_rq_at(j.kind >= 0 && j.kind < 4 ? kind_name[j.kind] : "a job");
        if (vk_tl_on()) { tl_job = j.tl; vk_tl_event(TL_EXEC_BEGIN, j.tl); }
        switch (j.kind) {
        case RJ_EXEC: backend_execute(j.a); break;
        case RJ_PRESENT:
            backend_present((NvnTexture *)(uintptr_t)j.a);
            if (j.result_seq) { renderer_submit(); *(uint64_t *)(uintptr_t)j.result_seq = renderer_fence_seq(); }
            break;
        case RJ_FENCE: { extern void nvn_sync_set_seq(uint64_t guest, uint64_t seq); nvn_sync_set_seq(j.a, renderer_fence_seq()); break; }
        case RJ_DESTROY: {
            NvnTexture *t = (NvnTexture *)(uintptr_t)j.a;
            extern void nvn_pools_forget_texture(NvnTexture *t);
            nvn_pools_forget_texture(t);  // [XCDE] T240 (objects.c)
            backend_texture_destroyed(t);
            free(t);
            break;
        }
        }
        vk_rq_at("idle (queue empty)");
        if (vk_tl_on()) vk_tl_event(TL_EXEC_END, j.tl);
        fast_mutex_lock(&rq_lock);
        rq_head++;
        if (j.kind == RJ_PRESENT) rq_presents--;
        rq_done = rq_head;
        fast_cond_broadcast(&rq_done_cv);
        fast_mutex_unlock(&rq_lock);
    }
    return NULL;
}

// [XCDE] decided and started once, whichever game thread asks first: an unguarded "on < 0" let two first callers start
// two render workers (LASRecomp bd76094: two render threads on one queue = a driver deadlock, a boot hang with no log)
static bool g_async_on;
static void backend_async_init(void) {
    const char *e = getenv("XCDE_ASYNC_RENDER");
    bool want = !e || atoi(e) != 0;
    g_async_on = !diag_deterministic() && want;
    if (g_async_on) {
        pthread_t th;
        pthread_create(&th, NULL, rq_worker, NULL);
        LOG("[vk] async render worker on\n");
    } else LOG("[vk] async render worker off\n");
}
bool backend_async(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, backend_async_init);
    return g_async_on;
}

static void scan_fences(uint64_t handle, uint64_t ticket, int depth);
static uint64_t rq_push_result(int kind, uint64_t a, uint64_t result_seq) {
    fast_mutex_lock(&rq_lock);
    while (rq_tail - rq_head >= RQ_N || (kind == RJ_PRESENT && rq_presents >= 2)) fast_cond_wait(&rq_done_cv, &rq_lock);
    if (kind == RJ_EXEC) scan_fences(a, rq_tail + 1, 0);  // (under the lock: its syncs carry this job's ticket before anyone waits)
    rq[rq_tail % RQ_N] = (RJob){kind, a, result_seq, vk_tl_on() ? vk_tl_frame() : 0};
    uint64_t ticket = ++rq_tail;
    if (kind == RJ_PRESENT) rq_presents++;
    fast_cond_signal(&rq_cv);
    fast_mutex_unlock(&rq_lock);
    return ticket;
}

static uint64_t rq_push(int kind, uint64_t a) { return rq_push_result(kind, a, 0); }
uint64_t backend_queue_present_fenced(NvnTexture *t, uint64_t *seq) {
    return rq_push_result(RJ_PRESENT, (uint64_t)(uintptr_t)t, (uint64_t)(uintptr_t)seq);
}

uint64_t backend_present_fenced_sync(NvnTexture *t) {
    backend_present(t); renderer_submit(); return renderer_fence_seq();
}

// [XCDE] T240 (diag/watchdog.c): the worker's state in a stall report - no locks (the stall may be inside one)
void backend_stall_report(FILE *f) {
    double secs = g_rq_where_ns ? (plat_now_ns() - g_rq_where_ns) / 1e9 : 0;
    fprintf(f, "[stall] render worker: %s (for %.1f s); jobs run %llu, queued %llu, presents queued %d; submissions %llu;"
               " build jobs queued %d busy %d, translations queued %d\n", g_rq_where ? g_rq_where : "?", secs,
            (unsigned long long)rq_head, (unsigned long long)rq_tail, rq_presents, (unsigned long long)submit_seq,
            (int)atomic_load(&g_jobs_queued), (int)atomic_load(&g_jobs_busy), (int)atomic_load(&g_xlat_queued));
}
// [XCDE] GitHub #265: lock-free check used by quick_exit_handler() so closing the window does not block on a wedged GPU.
bool backend_is_stalled(void) {
    uint64_t t = g_rq_where_ns;
    const char *w = g_rq_where;
    if (!t || !w || !strcmp(w, "idle (queue empty)")) return false;
    return plat_now_ns() - t > 2000000000ull;
}

void backend_wait_ticket(uint64_t ticket) {  // (guest threads) the worker has run every job up to that one
    fast_mutex_lock(&rq_lock);
    while (rq_done < ticket) fast_cond_wait(&rq_done_cv, &rq_lock);
    fast_mutex_unlock(&rq_lock);
}
void backend_drain(void) {
    fast_mutex_lock(&rq_lock);
    uint64_t t = rq_tail;
    fast_mutex_unlock(&rq_lock);
    backend_wait_ticket(t);
}

// the fences a list sets (CMD_FENCE_SYNC with a sync object), through its jumps and calls
static void scan_fences(uint64_t handle, uint64_t ticket, int depth) {
    extern void nvn_sync_mark(uint64_t guest, uint64_t ticket);
    uint64_t p = handle;
    for (int guard = 0; guard < 10000000; guard++) {
        CmdRec *r = (CmdRec *)(uintptr_t)p;
        switch (r->op) {
        case CMD_END: return;
        case CMD_JUMP: p = r->x[0]; continue;
        case CMD_CALL: {
            const uint64_t *h = (const uint64_t *)r->extra;
            for (uint64_t i = 0; i < r->x[0] && depth < 8; i++) scan_fences(h[i], ticket, depth + 1);
            break;
        }
        case CMD_FENCE_SYNC: if (r->x[1]) nvn_sync_mark(r->x[1], ticket); break;
        default: break;
        }
        p += r->size;
    }
}

void backend_queue_execute(uint64_t handle) { vk_tl_event(TL_LIST, 0); rq_push(RJ_EXEC, handle); }
uint64_t backend_queue_fence(uint64_t guest_sync) { return rq_push(RJ_FENCE, guest_sync); }
void backend_queue_present(NvnTexture *t) { rq_push(RJ_PRESENT, (uint64_t)(uintptr_t)t); }
void backend_queue_destroy(NvnTexture *t) { rq_push(RJ_DESTROY, (uint64_t)(uintptr_t)t); }

void backend_execute(uint64_t handle) {
    split_since = 0;
    if (atomic_exchange_explicit(&g_tex_uint_stale, false, memory_order_acquire)) {
        memset(st.tex_uint_dirty, 1, sizeof st.tex_uint_dirty);
        st.skey_gen = ++g_skey_gen;
    }
    uint64_t exec_t0 = (prof || metrics_on) ? plat_now_ns() : 0;
    exec_list(handle, 0);
    if (prof || metrics_on) {
        uint64_t dt = plat_now_ns() - exec_t0;
        if (prof) prof_exec += dt;
        cum_exec += dt;
    }
    static int sync_submit = -1;
    if (sync_submit < 0) sync_submit = getenv("LARECOMP_SYNC_SUBMIT") ? 1 : 0;
    if (sync_submit) renderer_flush();
    else renderer_submit();
}


// [XCDE] T260: opt-in buffered per-native-frame evidence; no game content or generated frames.
void vk_metrics_frame(uint64_t frame, uint64_t now, uint64_t present_ns) {
    static FILE *file; static bool initialized;
    static uint64_t last, previous[9];
    if (!initialized) {
        initialized=true; const char *path=getenv("XCDE_METRICS");
        if (!path || !*path) return;
        file=fopen(path,"w");
        if (!file) { LOG("[metrics] cannot write %s\n",path); return; }
        setvbuf(file,NULL,_IOFBF,65536);
        fprintf(file,"#gpu=%s\n#driver=%u\n#api=%u\n#preset=%d\n#resolution=%d\n#fps=%d\n#upscaler=%d\n#effects_off=%u\n",
                g_vk.props.deviceName,g_vk.props.driverVersion,g_vk.api_version,g_settings.quality_preset,
                g_settings.res_mode,g_settings.fps,g_settings.upscaler,g_settings.effects_off);
        fprintf(file,"#output=%ux%u\n#dynamic=%d:%d\n#aa=%d\n#dof_off=%d\n#game_blur=%d\n#upscale_quality=%d\n#frame_gen=%d\n#cutscenes=%d\n#vsync=%d\n#low_memory=%d\n#ram_mib=%d\n#logical_cpus=%d\n",
                g_vk.sc_extent.width,g_vk.sc_extent.height,g_settings.dynamic_min_height,g_settings.dynamic_max_height,
                g_settings.antialias,g_settings.dof_off,g_settings.game_blur,g_settings.upscale_quality,g_settings.frame_gen,
                g_settings.cutscene_mode,g_settings.vsync,g_settings.gpu_performance,SDL_GetSystemRAM(),SDL_GetNumLogicalCPUCores());
        fprintf(file,"frame,frame_ms,gpu_ms,exec_ms,wait_ms,present_ms,draws,submits,descriptor_hits,descriptor_updates,upload_mib,gmem_upload_mib,gmem_readback_mib,compile_jobs\n");
    }
    if (!file) return;
    uint64_t values[]={cum_exec,cum_wait,cum_draws,cum_submits,metric_desc_hits,metric_desc_updates,metric_gmem_upload,metric_gmem_readback,hc_upload};
    fprintf(file,"%llu,%.4f,%.4f,%.4f,%.4f,%.4f,%llu,%llu,%llu,%llu,%.4f,%.4f,%.4f,%d\n",
            (unsigned long long)frame,last ? (now-last)/1e6 : 0,vk_native_gpu_ms(),
            (values[0]-previous[0])/1e6,(values[1]-previous[1])/1e6,present_ns/1e6,
            (unsigned long long)(values[2]-previous[2]),(unsigned long long)(values[3]-previous[3]),
            (unsigned long long)(values[4]-previous[4]),(unsigned long long)(values[5]-previous[5]),
            (values[8]-previous[8])/1048576.0,(values[6]-previous[6])/1048576.0,(values[7]-previous[7])/1048576.0,
            atomic_load(&g_jobs_queued)+atomic_load(&g_jobs_busy)+atomic_load(&g_xlat_queued));
    memcpy(previous,values,sizeof values); last=now;
    if (frame%30==0 || diag_shot_path(frame+1)) fflush(file);
}
