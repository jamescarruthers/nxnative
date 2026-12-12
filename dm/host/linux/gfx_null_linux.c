// Linux / Android compat (dm/host/linux): the graphics backend's replay layer for the null host, in place of dm/gfx/nvn/nvn_mtl.m (and the parts of nvn_owner.m and
// nvn_capture.inc hle_nvn.c calls). The NVN record layer (dm/gfx/nvn/hle_nvn.c) is the real one; this file is what it hands its work to: a GPU that runs every submission
// at once and draws nothing. Until the Vulkan replay under dm/gfx replaces it, a game runs its frame loop here with no picture.
// What it does, so that a game's CPU side sees the GPU it expects (nvn_mtl.h's ordering convention: every CPU-visible effect of a submission happens after it completes):
//   - Submissions: mtl_exec walks the recorded commands (OP_JUMP, OP_CALL) and does their CPU-visible work, in the order the GPU would: buffer copies (OP_COPY_B2B),
//     fills (OP_CLEAR_BUF) and inline updates (OP_UPDATE_UB) into pool memory (GPU address = CPU address); event signals, counter reports and report values are
//     published at completion, counters before events, as nvn_mtl.m's post_run does. A FenceSync recorded in a command buffer takes this submission's fence.
//     mtl_sub_commit hands the submission to a completion thread (Metal's feedback handler), which publishes those writes, moves the completed fence and wakes waiters.
//   - Counter reports write NVNcounterData {counter, timestamp} with the timestamp in the NVN unit (nvn_timestamp.h); the counter is 0 (timestamps, and every counter of a GPU that ran
//     nothing: samples passed included, so occlusion queries see nothing drawn); ReportValue writes its value.
//   - Not done ([RED] once each when reached): drawing, dispatches, texture copies and clears (no host textures exist; a texture-to-buffer copy leaves the buffer as it was),
//     ReadTexels (zeros), DLSS, ray tracing, acceleration structures (sizes: refused, as on a Metal device without ray tracing).
//   - Presents are handed on at once and never shown: tickets complete, mtl_presented_time says "not reported" (0) as a windowless Metal host does, so hle_vi.c's frame history
//     falls back to its own vsync grid; there is no display link, so pacing is hle_nvn.c's own clock (the windowless path).
//   - Diagnostics of the Metal backend (texture dumps, screenshots, pass dumps, buffer snapshots, the pipeline prebuild tool): [RED] once, nothing written.
//   - Statistics: zeros. Bookkeeping that exists for Metal objects (residency, views, pipeline caches, snapshots of uniforms and uploads): accepted and dropped; the snapshot
//     switches report off (mtl_ub_snap_mode 0, mtl_b2t_snap_on 0, mtl_sb_snap_on 0), so hle_nvn.c makes none.
#include "../dm.h"
#include "../hle.h"
#include "../front.h"
#include "../../gfx/nvn/nvn_obj.h"
#include "../../gfx/nvn/nvn_mtl.h"
#include "../../gfx/nvn/nvn_queue.h"
#include "../../gfx/nvn/nvn_capture.h"
#include "../../gfx/nvn/nvn_timestamp.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int nvn_game_fps(void);   // hle_nvn.c

#define NULL_RED(k, ...) do { static _Atomic int once_; if (!atomic_exchange(&once_, 1)) LOG("[RED] graphics (null replay): " __VA_ARGS__); } while (0)
static void null_announce(void) {
    static _Atomic int once;
    if (!atomic_exchange(&once, 1))
        LOG("[RED] graphics: the null replay (linux/gfx_null_linux.c): NVN commands run for their CPU-visible effects only; nothing is drawn or shown");
}

// ---------- Memory pools: the ranges GPU addresses may name (mtl_pool_add, expanded outward to whole pages as nvn_mtl.m does) ----------
typedef struct { uint64_t lo, hi; const void *key; } range_t;
typedef struct { range_t *r; size_t n, cap; } range_set;
static pthread_mutex_t g_pool_mu = PTHREAD_MUTEX_INITIALIZER;
static range_set g_pools, g_vbufs, g_addressed;
static uint64_t page_lo(uint64_t a) { uint64_t pg = (uint64_t)getpagesize(); return a & ~(pg - 1); }
static uint64_t page_hi(uint64_t a) { uint64_t pg = (uint64_t)getpagesize(); return (a + pg - 1) & ~(pg - 1); }
static void rs_add(range_set *s, uint64_t lo, uint64_t hi, const void *key) {
    if (hi <= lo) return;
    if (s->n == s->cap) {
        size_t cap = s->cap ? s->cap * 2 : 64;
        range_t *r = realloc(s->r, cap * sizeof *r);
        if (!r) die("graphics (null replay): out of memory for the pool table");
        s->r = r; s->cap = cap;
    }
    s->r[s->n++] = (range_t){lo, hi, key};
}
static void rs_del_key(range_set *s, const void *key) { for (size_t i = 0; i < s->n;) if (s->r[i].key == key) s->r[i] = s->r[--s->n]; else i++; }
static void rs_del_overlap(range_set *s, uint64_t lo, uint64_t hi) { for (size_t i = 0; i < s->n;) if (s->r[i].lo < hi && lo < s->r[i].hi) s->r[i] = s->r[--s->n]; else i++; }
static int rs_holds(const range_set *s, uint64_t a, uint64_t n) {
    for (size_t i = 0; i < s->n; i++) if (a >= s->r[i].lo && n <= s->r[i].hi - a && a < s->r[i].hi) return 1;
    return 0;
}
static void pool_add(const void *mem, uint64_t size) { uint64_t a = (uint64_t)(uintptr_t)mem; rs_add(&g_pools, page_lo(a), page_hi(a + size), mem); }
void mtl_pool_add(const void *mem, uint64_t size) { pthread_mutex_lock(&g_pool_mu); pool_add(mem, size); pthread_mutex_unlock(&g_pool_mu); }
void mtl_pool_add_flags(const void *mem, uint64_t size, uint32_t flags) { (void)flags; mtl_pool_add(mem, size); }
void mtl_pool_del(const void *mem) { pthread_mutex_lock(&g_pool_mu); rs_del_key(&g_pools, mem); pthread_mutex_unlock(&g_pool_mu); }
void mtl_pool_replace(const void *const *del, int ndel, const void *const *add, const uint64_t *size, int nadd) {
    pthread_mutex_lock(&g_pool_mu);
    for (int i = 0; i < ndel; i++) rs_del_key(&g_pools, del[i]);
    for (int i = 0; i < nadd; i++) pool_add(add[i], size[i]);
    pthread_mutex_unlock(&g_pool_mu);
}
void mtl_pool_addressed(const void *mem, uint64_t size) { uint64_t a = (uint64_t)(uintptr_t)mem; pthread_mutex_lock(&g_pool_mu); rs_add(&g_addressed, a, a + size, NULL); pthread_mutex_unlock(&g_pool_mu); }
void mtl_pool_unaddress(const void *mem, uint64_t size) { uint64_t a = (uint64_t)(uintptr_t)mem; pthread_mutex_lock(&g_pool_mu); rs_del_overlap(&g_addressed, a, a + size); pthread_mutex_unlock(&g_pool_mu); }
void mtl_vbuf_add(const void *buf_obj, const void *pool, const void *mem, uint64_t size) {
    (void)pool; uint64_t a = (uint64_t)(uintptr_t)mem;
    pthread_mutex_lock(&g_pool_mu); rs_add(&g_vbufs, a, a + size, buf_obj); pthread_mutex_unlock(&g_pool_mu);
}
void mtl_vbuf_del(const void *buf_obj) { pthread_mutex_lock(&g_pool_mu); rs_del_key(&g_vbufs, buf_obj); pthread_mutex_unlock(&g_pool_mu); }
void mtl_vbuf_drop_range(const void *mem, uint64_t size) { uint64_t a = (uint64_t)(uintptr_t)mem; pthread_mutex_lock(&g_pool_mu); rs_del_overlap(&g_vbufs, a, a + size); pthread_mutex_unlock(&g_pool_mu); }
void mtl_vbuf_drop_pool(const void *pool) { (void)pool; }   // its buffers leave with mtl_vbuf_del / mtl_vbuf_drop_range, which hle_nvn.c calls for each
void mtl_vtex_drop_pool(const void *pool) { (void)pool; }
void mtl_vtouch_add(const void *mem, uint64_t size) { mtl_pool_addressed(mem, size); }
void mtl_alias_drop_pool(const void *pool) { (void)pool; }
void mtl_sp_phys_gone(const void *mem, uint64_t size) { (void)mem; (void)size; }
void mtl_sparse_alias_delta(int delta) { (void)delta; }
int mtl_addr_known(uint64_t addr, uint64_t len) {
    pthread_mutex_lock(&g_pool_mu);
    int ok = rs_holds(&g_pools, addr, len == MTL_LEN_UNKNOWN ? 1 : len);
    pthread_mutex_unlock(&g_pool_mu);
    return ok;
}
// Whether the replay may touch [a, a + n): in a pool, a buffer of a virtual pool, or a range the game holds a GPU address in
static int gpu_mem(uint64_t a, uint64_t n) {
    if (!n) return 1;
    if (n > UINT64_MAX - a) return 0;
    pthread_mutex_lock(&g_pool_mu);
    int ok = rs_holds(&g_pools, a, n) || rs_holds(&g_vbufs, a, n) || rs_holds(&g_addressed, a, n);
    pthread_mutex_unlock(&g_pool_mu);
    return ok;
}

// ---------- Submissions and their completion ----------
// post_t: a write published at completion (kind 1 event, 2 counter report); g_post is the submission being encoded (the caller holds the submit lock)
typedef struct { int kind; volatile uint32_t *val; uint32_t mode, v; uint64_t addr; } post_t;
typedef struct done_t { uint64_t fence; post_t *ops; size_t n; struct done_t *next; } done_t;
static post_t *g_post; static size_t g_npost, g_postcap;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER, g_work_cv = PTHREAD_COND_INITIALIZER;
static uint64_t g_fence, g_done;   // committed / completed submissions (under g_mu)
static done_t *g_q_first, *g_q_last;
static _Atomic uint64_t g_frame;
static void post(post_t o) {
    if (g_npost == g_postcap) {
        size_t cap = g_postcap ? g_postcap * 2 : 64;
        post_t *p = realloc(g_post, cap * sizeof *p);
        if (!p) die("graphics (null replay): out of memory for a submission's writes");
        g_post = p; g_postcap = cap;
    }
    g_post[g_npost++] = o;
}
static void counter_publish(uint64_t addr, uint64_t counter, uint64_t ts) {   // nvn_mtl.m post_counter_publish: the counter lands before the timestamp
    if (!(addr & 7)) {
        _Atomic uint64_t *dst = (_Atomic uint64_t *)(uintptr_t)addr;
        atomic_store_explicit(&dst[0], counter, memory_order_relaxed);
        atomic_store_explicit(&dst[1], ts, memory_order_release);
    } else {
        memcpy((void *)(uintptr_t)addr, &counter, sizeof counter);
        atomic_thread_fence(memory_order_release);
        memcpy((void *)(uintptr_t)(addr + sizeof counter), &ts, sizeof ts);
    }
}
static void *completion_main(void *unused) {
    (void)unused;
    pthread_setname_np("NVN null GPU");
    pthread_mutex_lock(&g_mu);
    for (;;) {
        while (!g_q_first) pthread_cond_wait(&g_work_cv, &g_mu);
        done_t *d = g_q_first; g_q_first = d->next; if (!g_q_first) g_q_last = NULL;
        pthread_mutex_unlock(&g_mu);
        uint64_t ts = nvn_timestamp_from_ns(guest_ns());
        for (size_t i = 0; i < d->n; i++) if (d->ops[i].kind == 2) counter_publish(d->ops[i].addr, d->ops[i].v, ts);
        for (size_t i = 0; i < d->n; i++) if (d->ops[i].kind == 1) nvn_event_publish_gpu(d->ops[i].val, d->ops[i].mode, d->ops[i].v, d->fence);
        pthread_mutex_lock(&g_mu);
        if (d->fence > g_done) g_done = d->fence;
        pthread_cond_broadcast(&g_cv);
        pthread_mutex_unlock(&g_mu);
        nvn_queue_gpu_progress();
        free(d->ops); free(d);
        pthread_mutex_lock(&g_mu);
    }
    return NULL;
}
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static void completion_start(void) { pthread_t t; if (pthread_create(&t, NULL, completion_main, NULL)) die("graphics (null replay): cannot start the completion thread"); pthread_detach(t); }

void mtl_prepare(void) { null_announce(); }
void mtl_sub_begin(void) { pthread_once(&g_once, completion_start); g_npost = 0; }
void mtl_sub_ready(uint64_t guest_ns_) { (void)guest_ns_; }
void mtl_sub_event(volatile uint32_t *val, uint32_t mode, uint32_t v) { post((post_t){1, val, mode, v, 0}); }
void mtl_sub_counter(uint64_t addr, uint32_t type) {
    if (type == NVN_COUNTER_TYPE_SAMPLES_PASSED) NULL_RED(0, "occlusion queries report 0 samples passed (nothing is drawn)");
    post((post_t){2, NULL, type, 0, addr});
}
void mtl_sub_report_value(uint64_t addr, uint32_t v) { post((post_t){2, NULL, NVN_COUNTER_TYPE_TIMESTAMP, v, addr}); }
void mtl_sub_copy(uint64_t src, uint64_t dst, uint64_t n) {
    if (!gpu_mem(src, n) || !gpu_mem(dst, n)) { NULL_RED(0, "a buffer copy names memory in no pool (src %#llx dst %#llx, %llu bytes): skipped", (unsigned long long)src, (unsigned long long)dst, (unsigned long long)n); return; }
    memmove((void *)(uintptr_t)dst, (const void *)(uintptr_t)src, n);
}
uint64_t mtl_sub_commit(void) {
    pthread_once(&g_once, completion_start);
    done_t *d = calloc(1, sizeof *d);
    if (!d) die("graphics (null replay): out of memory for a submission");
    d->n = g_npost;
    if (g_npost) { d->ops = malloc(g_npost * sizeof *d->ops); if (!d->ops) die("graphics (null replay): out of memory for a submission"); memcpy(d->ops, g_post, g_npost * sizeof *d->ops); }
    g_npost = 0;
    pthread_mutex_lock(&g_mu);
    d->fence = ++g_fence;
    if (g_q_last) g_q_last->next = d; else g_q_first = d;
    g_q_last = d;
    pthread_cond_signal(&g_work_cv);
    pthread_mutex_unlock(&g_mu);
    return d->fence;
}
uint64_t mtl_completed_fence(void) { pthread_mutex_lock(&g_mu); uint64_t d = g_done; pthread_mutex_unlock(&g_mu); return d; }
uint64_t mtl_last_fence(void) { pthread_mutex_lock(&g_mu); uint64_t f = g_fence; pthread_mutex_unlock(&g_mu); return f; }
int mtl_wait(uint64_t fence, uint64_t timeout_ns) {
    pthread_mutex_lock(&g_mu);
    if (g_done < fence && timeout_ns) {
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
        uint64_t add = timeout_ns > 3600ull * 1000000000ull ? 3600ull * 1000000000ull : timeout_ns;
        ts.tv_sec += (time_t)(add / 1000000000ull); ts.tv_nsec += (long)(add % 1000000000ull);
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        while (g_done < fence) {
            if (timeout_ns == UINT64_MAX) pthread_cond_wait(&g_cv, &g_mu);
            else if (pthread_cond_timedwait(&g_cv, &g_mu, &ts)) break;
        }
    }
    int ok = g_done >= fence;
    pthread_mutex_unlock(&g_mu);
    return ok;
}
int mtl_wait_acq(uint64_t fence, uint64_t timeout_ns) { return mtl_wait(fence, timeout_ns); }
void mtl_finish(void) { mtl_wait(mtl_last_fence(), UINT64_MAX); }
void mtl_drain(void) { mtl_finish(); }
void mtl_suspend_drain(void) { mtl_finish(); }

// The replay of one recording: its CPU-visible effects, in order
static void exec_list(const uint8_t *p, int depth) {
    if (depth > 64) { NULL_RED(0, "command lists call each other more than 64 deep: the rest is skipped"); return; }
    for (;;) {
        op_hdr h; memcpy(&h, p, sizeof h);
        const uint8_t *a = p + 8;
        switch (h.op) {
            case OP_END: return;
            case OP_JUMP: { const uint8_t *t; memcpy(&t, a, 8); p = t; continue; }
            case OP_CALL: { uint64_t t; memcpy(&t, a, 8); exec_list((const uint8_t *)(uintptr_t)t, depth + 1); break; }
            case OP_SIGNAL_EVENT: { volatile uint32_t *val; uint32_t m, v; memcpy(&val, a, 8); memcpy(&m, a + 8, 4); memcpy(&v, a + 12, 4); mtl_sub_event(val, m, v); break; }
            case OP_REPORT_COUNTER: { uint64_t t, ad; memcpy(&t, a, 8); memcpy(&ad, a + 8, 8); mtl_sub_counter(ad, (uint32_t)t); break; }
            case OP_REPORT_VALUE: { p_report_value rv; memcpy(&rv, a, sizeof rv); mtl_sub_report_value(rv.addr, rv.value); break; }
            case OP_FENCE_SYNC: { sync_t *s; memcpy(&s, a, 8); pthread_mutex_lock(&g_mu); s->fence = g_fence + 1; pthread_mutex_unlock(&g_mu); s->fenced = 1; break; }
            case OP_COPY_B2B: { uint64_t s_, d, n; memcpy(&s_, a, 8); memcpy(&d, a + 8, 8); memcpy(&n, a + 16, 8); mtl_sub_copy(s_, d, n); break; }
            case OP_UPDATE_UB: { uint64_t d, n; memcpy(&d, a, 8); memcpy(&n, a + 8, 8);
                if (!gpu_mem(d, n)) { NULL_RED(0, "a uniform update names memory in no pool (%#llx, %llu bytes): skipped", (unsigned long long)d, (unsigned long long)n); break; }
                memcpy((void *)(uintptr_t)d, a + 16, n); break; }
            case OP_CLEAR_BUF: { p_clear_buf cb; memcpy(&cb, a, sizeof cb);
                if (!gpu_mem(cb.addr, cb.size)) { NULL_RED(0, "a buffer clear names memory in no pool (%#llx, %llu bytes): skipped", (unsigned long long)cb.addr, (unsigned long long)cb.size); break; }
                uint8_t *d = (uint8_t *)(uintptr_t)cb.addr;
                for (uint64_t i = 0; i + 4 <= cb.size; i += 4) memcpy(d + i, &cb.value, 4);
                break; }
            case OP_DRAW: case OP_DRAW_IDX: case OP_MULTI_DRAW: case OP_DRAW_TEX: NULL_RED(0, "draws are not executed"); break;
            case OP_DISPATCH: NULL_RED(0, "compute dispatches are not executed: their buffer writes do not happen"); break;
            case OP_COPY_T2B: NULL_RED(0, "texture-to-buffer copies are not executed: the buffer keeps its contents"); break;
            case OP_COPY_B2T: case OP_COPY_T2T: case OP_CLEAR_TEX: case OP_CLEAR_COLOR: case OP_CLEAR_DS: NULL_RED(0, "texture copies and clears are not executed (no host textures)"); break;
            case OP_DLSS: NULL_RED(0, "DLSS is not executed"); break;
            case OP_AS_BUILD: case OP_AS_COPY: case OP_RT_DISPATCH: NULL_RED(0, "ray tracing is not executed"); break;
            default:
                if (h.op >= OP_COUNT_) { NULL_RED(0, "unknown command record %u (size %u): the rest of the list is skipped", h.op, h.size); return; }
                break;   // state: nothing to keep without a renderer
        }
        if (h.size < 8) { NULL_RED(0, "command record %u with size %u: the rest of the list is skipped", h.op, h.size); return; }
        p += h.size;
    }
}
void mtl_exec(const uint8_t *handle) { if (handle) exec_list(handle, 0); }
void mtl_exec_rest(const uint64_t *handles, int n) { (void)handles; (void)n; }   // nvn_mtl.m's lookahead over the submission's next handles; nothing to look ahead for

// ---------- Device and queue state ----------
void mtl_set_depth_zero(int on) { (void)on; }
void mtl_device_reset_depth(void) { null_announce(); }
void mtl_set_origin_lower_left(int on) { (void)on; }
void mtl_set_queue_origin_lower_left(int on) { (void)on; }
void mtl_queue_activate(uint64_t serial) { (void)serial; }
void mtl_queue_forget(uint64_t serial) { (void)serial; }
void mtl_dlss_forget(uint64_t serial) { (void)serial; }
void mtl_set_frame(uint64_t f) { atomic_store(&g_frame, f); }
void mtl_set_tex_pool_n(int n) { (void)n; }
void mtl_set_samp_pool_n(int n) { (void)n; }
void mtl_reg_tex(int id, const tex_t *t, const view_t *v) { (void)id; (void)t; (void)v; }
void mtl_reg_image(int id, const tex_t *t, const view_t *v) { (void)id; (void)t; (void)v; }
void mtl_reg_samp(int id, const samp_par *p) { (void)id; (void)p; }
void mtl_pc_claim(void) {}
int mtl_ub_snap_mode(void) { return 0; }
int mtl_b2t_snap_on(void) { return 0; }
int mtl_sb_snap_on(void) { return 0; }
int mtl_sub_stream_on(void) { return 0; }
int mtl_probe_ramp_on(void) { return 0; }
uint32_t mtl_cs_ro_mask(uint64_t serial) { (void)serial; return 0; }
mtl_ubq *mtl_ubq_begin(void) { return NULL; }
void mtl_ubq_take(mtl_ubq *t, uint64_t addr, uint64_t size) { (void)t; (void)addr; (void)size; }
void mtl_ubq_seal(mtl_ubq *t) { (void)t; }
void mtl_ubq_set(mtl_ubq *t) { (void)t; }
void mtl_ubq_release(mtl_ubq *t, uint64_t fence) { (void)t; (void)fence; }
mtl_b2tq *mtl_b2tq_begin(void) { return NULL; }
void mtl_b2tq_take(mtl_b2tq *t, const void *copy_rec, uint32_t rec_size, uint32_t rec_off) { (void)t; (void)copy_rec; (void)rec_size; (void)rec_off; }
void mtl_b2tq_seal(mtl_b2tq *t) { (void)t; }
void mtl_b2tq_set(mtl_b2tq *t, const uint8_t *cmd_base) { (void)t; (void)cmd_base; }
void mtl_b2tq_release(mtl_b2tq *t, uint64_t fence) { (void)t; (void)fence; }
mtl_sbq *mtl_sbq_begin(void) { return NULL; }
void mtl_sbq_take(mtl_sbq *t, uint64_t addr, uint64_t size) { (void)t; (void)addr; (void)size; }
void mtl_sbq_seal(mtl_sbq *t) { (void)t; }
void mtl_sbq_set(mtl_sbq *t) { (void)t; }
void mtl_sbq_release(mtl_sbq *t, uint64_t fence) { (void)t; (void)fence; }
void mtl_arch_save(int wait_ms, int ending) { (void)wait_ms; (void)ending; }   // no pipeline archive
void mtl_warm_stop(void) {}
void mtl_set_present_suspended(int on) { (void)on; }
void mtl_drop_queued_presents(void) {}
int mtl_depth_bounds_hw(void) { return 0; }
void mtl_wait_gl_event(void *event, uint64_t value) { (void)event; (void)value; NULL_RED(0, "a wait on the GL layer's event: there is no GL layer, it passes"); }
int mtl_pso_prebuild_tool(void) {   // main.c: 0 = not a tool run
    const char *e = getenv("DM_PSO_PREBUILD");
    if (e && (!strcmp(e, "tool") || !strcmp(e, "export"))) { LOG("[RED] DM_PSO_PREBUILD=%s: the pipeline prebuild is the Metal backend's; nothing is built", e); return 1; }
    return 0;
}

// ---------- Programs and textures ----------
// Programs: the Metal backend pins its host objects by serial; without them, a snapshot is the copy alone
void mtl_prog_snapshot_pin(prog_t *copy, const prog_t *source) { *copy = *source; }
void mtl_prog_snapshot(prog_t *copy, const prog_t *source) { *copy = *source; }
void mtl_prog_release(prog_t *p) { (void)p; }
void mtl_prog_unpin(prog_t *p) { (void)p; }
void mtl_prog_forget(const prog_t *p) { (void)p; }
void mtl_prog_prefetch(const prog_t *p) { (void)p; }
// nvn_owner.m: an immutable copy of the program for the records. Nothing reads the records' programs here, and hle_nvn.c keeps the game's descriptor alive while it is bound
const prog_t *own_prog_record(const prog_t *p) { return p; }
int mtl_rt_program_set(prog_t *program, int count, const NVNshaderData *modules, uint32_t trace_depth, uint32_t callable_depth, uint32_t flags) {
    (void)program; (void)count; (void)modules; (void)trace_depth; (void)callable_depth; (void)flags;
    NULL_RED(0, "ray-tracing programs are not supported: initialization fails");
    return 0;
}
void mtl_rt_group_handle(const prog_t *program, const int32_t indices[3], void *out16) {
    (void)program; (void)indices;
    NULL_RED(0, "ray-tracing shader-group handles: zeros");
    memset(out16, 0, 16);
}
void mtl_as_sizes(const nvn_as_build *build, uint64_t *storage, uint64_t *scratch, uint64_t *update) {
    (void)build; (void)storage; (void)scratch; (void)update;
    die("[RED] graphics (null replay): acceleration structures are not supported (as on a Metal device without ray tracing)");
}
void mtl_tex_init(const tex_t *t) { (void)t; }
int mtl_tex_init_gl(tex_t *t, uint32_t name) { (void)t; NULL_RED(0, "NVN texture import from GL texture %u: there is no GL layer", name); return 0; }
int mtl_tex_release(tex_t *t) { (void)t; return 1; }
void mtl_tex_pin(uint64_t serial) { (void)serial; }
void mtl_tex_unpin(uint64_t serial) { (void)serial; }
void mtl_tex_cpu_written(const tex_t *t) { (void)t; }
void mtl_tex_gpu_written(const tex_t *t) { (void)t; }
void mtl_tex_linear_cpu_written(const tex_t *t) { (void)t; }
void mtl_tex_storage_cpu_written(const tex_t *t) { (void)t; }
int mtl_tex_movie_active(const tex_t *t) { (void)t; return 0; }
void mtl_tex_movie_drop(const tex_t *t) { (void)t; }
int mtl_tex_movie_write(const tex_t *t, const void *src, int w, int h, size_t row) { (void)t; (void)src; (void)w; (void)h; (void)row; return 0; }   // 0: not taken, the caller writes guest memory
int mtl_tex_write_subregion(const tex_t *t, unsigned level, unsigned layer0, const NVNcopyRegion *r, const uint8_t *src, size_t row, size_t img, int bw, int bh, int bpb) {
    (void)t; (void)level; (void)layer0; (void)r; (void)src; (void)row; (void)img; (void)bw; (void)bh; (void)bpb;
    return 0;   // not taken: the caller writes the texels into the texture's storage
}
void mtl_read_texels(const tex_t *t, unsigned level, unsigned layer0, const NVNcopyRegion *r, uint8_t *dst, size_t row, size_t img) {
    (void)t; (void)level; (void)layer0;
    NULL_RED(0, "ReadTexels: no host textures; the region reads as zeros");
    size_t nz = r->depth ? (size_t)r->depth : 1, nrow = r->height > 0 ? (size_t)r->height : 1;
    for (size_t z = 0; z < nz; z++) for (size_t y = 0; y < nrow; y++) memset(dst + z * img + y * row, 0, row);
}

// ---------- Presents and the screen ----------
static pthread_mutex_t g_pq_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_presents;
uint64_t mtl_present(const tex_t *t, double period_s, const int crop[4], unsigned flags, uint64_t *copy) {
    (void)t; (void)period_s; (void)crop; (void)flags;
    null_announce();
    if (copy) *copy = 0;
    pthread_mutex_lock(&g_pq_mu); uint64_t tk = ++g_presents; pthread_mutex_unlock(&g_pq_mu);
    return tk;
}
void mtl_present_recorded(uint64_t frame) { (void)frame; }
void mtl_present_progress(uint64_t *queued, uint64_t *done) { pthread_mutex_lock(&g_pq_mu); *queued = *done = g_presents; pthread_mutex_unlock(&g_pq_mu); }
void mtl_present_wait_texture(uint64_t ticket, uint64_t copy) { (void)ticket; (void)copy; }
int mtl_present_texture_ready(uint64_t ticket, uint64_t copy) { (void)ticket; (void)copy; return 1; }
int mtl_present_screen_wait_timeout(double period, uint64_t timeout_ns, uint64_t *waited_ns) { (void)period; (void)timeout_ns; if (waited_ns) *waited_ns = 0; return 1; }
int mtl_present_screen_ready(void) { return 1; }
int mtl_snap_on(void) { return 0; }
int mtl_snap_acquire_ready(void) { return 1; }
int mtl_snap_acquire_wait_timeout(uint64_t timeout_ns, uint64_t *waited_ns) { (void)timeout_ns; if (waited_ns) *waited_ns = 0; return 1; }
double mtl_presented_time(uint64_t n) { (void)n; return 0; }   // not reported, as without a window
int mtl_present_queue_ms(uint64_t n, double *ms) { (void)n; (void)ms; return 0; }
void mtl_frame_pacing_times(uint64_t n, uint64_t since, double *a, double *b) { (void)n; (void)since; *a = *b = 0; }
void mtl_present_layer(uint32_t w, uint32_t h) { (void)w; (void)h; }
void mtl_present_screen(uint32_t w, uint32_t h) { (void)w; (void)h; }
void mtl_set_fstep_fine(int on) { (void)on; }
void mtl_set_vrr_fps(int fps) { (void)fps; }
void mtl_set_present_cap_fps(int fps) { (void)fps; }
uint32_t mtl_present_qos(void) { return 0; }
void mtl_ub_present(double iv_ms) { (void)iv_ms; }
int mtl_has_window(void) { return 0; }
int mtl_display_hz(void) { return 0; }
int mtl_fps_target(void) {   // as nvn_mtl.m: DM_FPS 30 / 60 pins it, else the game's own rate where it is 30, 40 or 120, else 60
    const char *e = getenv("DM_FPS"); int env = e ? atoi(e) : -1;
    if (env == 30 || env == 60) return env;
    int g = nvn_game_fps();
    return g == 30 || g == 40 || g == 120 ? g : 60;
}
int mtl_link_active(void) { return 0; }
int mtl_link_stalled(void) { return 0; }
int mtl_link_rate(void) { return 60; }
int mtl_link_ready_tick(int vsyncs) { (void)vsyncs; return 1; }
int mtl_link_ready_ticks(int ticks) { (void)ticks; return 1; }
int mtl_link_wait_tick(int vsyncs, uint64_t timeout_ns) { (void)vsyncs; (void)timeout_ns; return 0; }
int mtl_link_wait_ticks(int ticks, uint64_t timeout_ns) { (void)ticks; (void)timeout_ns; return 0; }
int mtl_link_tick(uint64_t n, double *target, double *lead_ms, int *ticks, double *gap_ms) { (void)n; (void)target; (void)lead_ms; (void)ticks; (void)gap_ms; return 0; }
uint64_t mtl_link_drain_take_ns(void) { return 0; }
int mtl_hdr_requested(void) { const char *e = getenv("DM_HDR"); int m = e ? atoi(e) : 0; return m == 1 || m == 2 ? m : 0; }
int mtl_hdr_vi(uint16_t *peak) { *peak = 0; return 0; }   // SDR: no screen with EDR headroom
int mtl_hdr_vi_answer(void) { return 0; }
int mtl_gpu_done(uint64_t f, uint64_t *t1) { (void)f; (void)t1; return -1; }   // no per-frame GPU record
double mtl_gpu_ms(uint64_t f) { (void)f; return -1; }
double mtl_gpu_queue_ms(uint64_t f) { (void)f; return -1; }
int mtl_gpu_span(uint64_t f, uint64_t *t0, uint64_t *t1) { (void)f; (void)t0; (void)t1; return 0; }
void mtl_ab_gpu(uint64_t f, double gpu_ms, double frame_ms) { (void)f; (void)gpu_ms; (void)frame_ms; }

// ---------- Statistics: nothing counted ----------
#define Z(p) do { if (p) *(p) = 0; } while (0)
void mtl_vbuf_stats(uint64_t *a, uint64_t *b, uint64_t *c, uint64_t *d, uint64_t *e, uint64_t *f) { Z(a); Z(b); Z(c); Z(d); Z(e); Z(f); }
void mtl_pool_stats(uint64_t s[POOL_STATS]) { memset(s, 0, POOL_STATS * sizeof *s); }
void mtl_res_counts(uint32_t tick, const char *why) { (void)tick; (void)why; }
void mtl_res_snapshot(mtl_res_count *out) { memset(out, 0, sizeof *out); }
void mtl_res_stats(char *out, size_t n) { if (n) out[0] = 0; }
void mtl_args_stats(uint64_t *a, uint64_t *b, uint64_t *c) { Z(a); Z(b); Z(c); }
void mtl_barrier_stats(uint64_t *a, uint64_t *b) { Z(a); Z(b); }
void mtl_bw(uint64_t *a, uint64_t *b, uint64_t *c) { Z(a); Z(b); Z(c); }
unsigned mtl_cpu_tex_count(void) { return 0; }
void mtl_create_ns(uint64_t *a, uint64_t *b) { Z(a); Z(b); }
void mtl_create_stats(uint64_t *a, uint64_t *b) { Z(a); Z(b); }
void mtl_cshoist_stats(uint64_t *a, uint64_t *b, uint64_t *c) { Z(a); Z(b); Z(c); }
uint64_t mtl_cut_count(void) { return 0; }
uint64_t mtl_copy_cut_count(void) { return 0; }
uint64_t mtl_blit_splits(void) { return 0; }
void mtl_dbnd_stats(uint64_t *a, uint64_t *b, uint64_t *c, uint64_t *d) { Z(a); Z(b); Z(c); Z(d); }
void mtl_dispatch_barrier_stats(uint64_t *a, uint64_t *b, uint64_t *c, uint64_t *d) { Z(a); Z(b); Z(c); Z(d); }
uint64_t mtl_drawable_ns_take(void) { return 0; }
void mtl_fb_stats(uint64_t *a, uint64_t *b, uint64_t *c, uint64_t *d) { Z(a); Z(b); Z(c); Z(d); }
uint64_t mtl_geocomp_stats(char *out, size_t n) { if (n) out[0] = 0; return 0; }
void mtl_geohoist_stats(uint64_t *a, uint64_t *b, uint64_t *c) { Z(a); Z(b); Z(c); }
void mtl_geomesh_stats(uint64_t *a, uint64_t *b, uint64_t *c, uint64_t *d, uint64_t *e) { Z(a); Z(b); Z(c); Z(d); Z(e); }
void mtl_gsb_stats(uint64_t *a, uint64_t *b) { Z(a); Z(b); }
void mtl_hybrid_stats(uint64_t *a, uint64_t *b, uint64_t *c) { Z(a); Z(b); Z(c); }
void mtl_lc_stats(uint64_t *a, uint64_t *b) { Z(a); Z(b); }
uint64_t mtl_pkg_edge_skips(void) { return 0; }
void mtl_pkg_edge_stats(uint64_t *a, uint64_t *b, uint64_t *c, uint64_t *d, uint64_t *e) { Z(a); Z(b); Z(c); Z(d); Z(e); }
uint64_t mtl_pkg_miss(void) { return 0; }
void mtl_pkg_stats(uint64_t *a, uint64_t *b) { Z(a); Z(b); }
void mtl_pso_line(char *out, size_t n) { if (n) out[0] = 0; }
void mtl_sm_stats(uint64_t *a, uint64_t *b, uint64_t *c) { Z(a); Z(b); Z(c); }
void mtl_spare_stats(uint64_t *a, uint64_t *b, uint64_t *c) { Z(a); Z(b); Z(c); }
void mtl_stats(uint64_t *a, uint64_t *b) { Z(a); Z(b); }
void mtl_tf_stats(uint64_t v[4]) { memset(v, 0, 4 * sizeof *v); }
void mtl_ubd_stats(uint64_t *a, uint64_t *b) { Z(a); Z(b); }
void mtl_ubp_stats(uint64_t *a, uint64_t *b, uint64_t *c) { Z(a); Z(b); Z(c); }
void mtl_ubp_why(uint64_t w[6]) { memset(w, 0, 6 * sizeof *w); }
uint64_t mtl_udc_saved_bytes(void) { return 0; }
uint64_t mtl_upload_bytes(void) { return 0; }
uint64_t mtl_upload_gpu_ns_take(void) { return 0; }
uint64_t mtl_upload_ns_take(void) { return 0; }
void mtl_use_stats(uint64_t *a, uint64_t *b) { Z(a); Z(b); }
void mtl_wt_stats(uint64_t *a, uint64_t *b) { Z(a); Z(b); }
void mtl_alloc_stats(uint64_t *a, uint64_t *b, int *n) { Z(a); Z(b); Z(n); }
void mtl_mem_stat(unsigned long long frame, unsigned long long mb) { (void)frame; (void)mb; }
#undef Z

// ---------- The Metal backend's diagnostics (DM_CTL commands, hle_hid.c): not available ----------
void dm_gfx_bufsnap(const char *key, uint64_t a, size_t n, const char *path) { (void)key; (void)a; (void)n; NULL_RED(0, "buffer snapshot (%s) not written: the Metal backend's diagnostic", path ? path : "-"); }
void dm_gfx_memtrim(void) {}   // no GPU memory to give back
void dm_gfx_passdump_next(long n) { (void)n; NULL_RED(0, "pass dumps are the Metal backend's diagnostic"); }
void dm_gfx_restop(void) { NULL_RED(0, "the resource report is the Metal backend's diagnostic"); }
void dm_gfx_shot_at(long k, const char *path) { (void)k; NULL_RED(0, "screenshot %s not written: nothing is drawn", path ? path : "-"); }
void dm_gfx_texdump_next(const char *path) { (void)path; NULL_RED(0, "texture dumps are the Metal backend's diagnostic"); }
void dm_gfx_texlist(int target) { (void)target; NULL_RED(0, "texture lists are the Metal backend's diagnostic"); }
void dm_gfx_texraw(uint64_t serial, const char *path) { (void)serial; (void)path; NULL_RED(0, "raw texture dumps are the Metal backend's diagnostic"); }

// ---------- The command capture's hooks (nvn_capture.inc, compiled into nvn_mtl.m) ----------
void nvn_cap_submit(int n, const uint64_t *handles) { (void)n; (void)handles; if (getenv("DM_NVN_CAPTURE")) NULL_RED(0, "DM_NVN_CAPTURE: the capture writer is the Metal backend's (nvn_capture.inc); nothing captured"); }
void nvn_cap_present(const tex_t *t, const int crop[4]) { (void)t; (void)crop; }
void nvn_cap_queue(uint64_t serial, int waits) { (void)serial; (void)waits; }
