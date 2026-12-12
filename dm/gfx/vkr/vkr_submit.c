// Submissions, completion and present on Vulkan. One submission (mtl_sub_begin .. mtl_sub_commit) is one primary command buffer, submitted with vkQueueSubmit2 and signalling one
// timeline semaphore to its fence value (1, 2, 3, ...). The completion thread waits for each submission in order, then runs what its completion makes visible to the guest
// (pool ranges copied back for the copy backing, event writes, counter reports), then publishes the fence (mtl_completed_fence) and wakes the waiters: a sync object a game waits
// on is ready only once the GPU work and those effects are done (nvn_mtl.h).
// Present has no window yet: the texture is copied into host memory, the "screen" (vkr_screen), which a test or DM_NVN_SHOT reads; the Android surface comes later.
#include "vkr.h"
#include "../nvn/nvn_timestamp.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>

uint64_t guest_ns(void);
void *vkr_pool_take_writes(size_t *n);
void vkr_pool_writes_done(void *w, size_t n);
int vkr_pools_copying(void);

typedef struct { int kind; volatile uint32_t *val; uint32_t mode, v; uint64_t addr, value; uint64_t *ctr; int which; } post_op;   // kind 0 event, 1 counter (value, timestamp), 2 timestamp only, VKR_Q_* queries (ctr: the NVN queue's counters, which: VKR_C_*)
typedef struct { VkDescriptorPool *p; uint32_t n, cap; } pool_list;
struct vkr_sub {
    VkCommandPool cpool; VkCommandBuffer cb; uint64_t fence;
    pool_list dp; VkDescriptorPool dcur;
    vkr_buffer *scr; uint32_t nscr, cscr; VkDeviceSize scr_at;
    post_op *post; uint32_t npost, cpost;
    uint64_t *tex; uint32_t ntex, ctex;
    void *writes; size_t nwrites;
    void (*done)(void *); void *done_arg;   // a present's own completion work
    VkSemaphore wait_bin, sig_bin;          // a present to a swapchain: the image's acquire, and what its present waits for
    VkQueryPool qpool[VKR_NQP]; uint32_t qn[VKR_NQP];   // queries of each kind (VKR_QP_*): the pool (made at first use, kept with the submission) and how many this use took
    struct vkr_sub *next;
};

static VkSemaphore g_tl, g_gate;
static uint64_t g_gate_value;
static pthread_mutex_t g_rec_mu = PTHREAD_MUTEX_INITIALIZER;   // held from a submission's open to its commit
static pthread_t g_owner; static int g_owned;
static vkr_sub *g_open, *g_free;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;        // the pending list, the fences
static pthread_mutex_t g_queue_mu = PTHREAD_MUTEX_INITIALIZER;  // the queue (submissions, presents: Vulkan wants them externally synchronized)
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static vkr_sub *g_pend_head, *g_pend_tail;
static uint64_t g_last;                     // the fence of the most recent commit
static _Atomic uint64_t g_done;             // completed and published
typedef struct dead_buf { VkBuffer b; VkDeviceMemory m; void *host; uint64_t fence; struct dead_buf *next; } dead_buf;   // host: host memory the completion thread may still write
static dead_buf *g_dead_bufs;
static int g_up;

static void *completion_thread(void *arg);
// Process exit: the completion thread stops before the exit handlers run. The Vulkan loader, the driver and any layer were loaded (and registered their static destructors) before
// this handler was, so it runs first: a completion thread still calling Vulkan while the validation layer's destructors ran crashed the Linux tests at exit, about one run in forty
// (in sub_recycle, after the test's last wait had returned). It finishes what is in flight unless that does not complete within a second (a lost device, a test gate left shut)
static int g_stop, g_thread_done;
static pthread_t g_thread;
static void submit_shutdown(void) {
    pthread_mutex_lock(&g_mu);
    g_stop = 1; pthread_cond_broadcast(&g_cv);
    struct timespec dl; clock_gettime(CLOCK_REALTIME, &dl); dl.tv_sec += 2;
    while (!g_thread_done) if (pthread_cond_timedwait(&g_cv, &g_mu, &dl) == ETIMEDOUT) break;
    int done = g_thread_done;
    pthread_mutex_unlock(&g_mu);
    if (done) pthread_join(g_thread, NULL);
    else VKR_LOG("[RED] [vk] process exit: the completion thread did not stop within 2 s (a submission that never completes); exiting with it running");
}
void vkr_submit_init(void) {
    VkSemaphoreTypeCreateInfo ti = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, NULL, VK_SEMAPHORE_TYPE_TIMELINE, 0};
    VkSemaphoreCreateInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &ti, 0};
    if (vkCreateSemaphore(g_vk.dev, &si, NULL, &g_tl) || vkCreateSemaphore(g_vk.dev, &si, NULL, &g_gate)) { VKR_LOG("[RED] [vk] no timeline semaphore"); return; }
    if (pthread_create(&g_thread, NULL, completion_thread, NULL)) { VKR_LOG("[RED] [vk] no completion thread"); return; }
    atexit(submit_shutdown);
    g_up = 1;
}

// ---------- the open submission ----------
static vkr_sub *sub_new(void) {
    pthread_mutex_lock(&g_mu); vkr_sub *s = g_free; if (s) g_free = s->next; pthread_mutex_unlock(&g_mu);
    if (!s) {
        s = calloc(1, sizeof *s);
        VkCommandPoolCreateInfo ci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_TRANSIENT_BIT, g_vk.qfam};
        vkCreateCommandPool(g_vk.dev, &ci, NULL, &s->cpool);
        VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, s->cpool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        vkAllocateCommandBuffers(g_vk.dev, &ai, &s->cb);
    }
    s->next = NULL;
    return s;
}
static void sub_recycle(vkr_sub *s) {
    vkResetCommandPool(g_vk.dev, s->cpool, 0);
    for (uint32_t i = 0; i < s->dp.n; i++) vkResetDescriptorPool(g_vk.dev, s->dp.p[i], 0);
    s->dcur = s->dp.n ? s->dp.p[0] : VK_NULL_HANDLE;
    // scratch: keep the first block, drop the rest (a large upload's block is not kept for ever)
    for (uint32_t i = 1; i < s->nscr; i++) vkr_buffer_drop(&s->scr[i]);
    s->nscr = s->nscr ? 1 : 0; s->scr_at = 0;
    for (int k = 0; k < VKR_NQP; k++) if (s->qn[k]) { vkResetQueryPool(g_vk.dev, s->qpool[k], 0, s->qn[k]); s->qn[k] = 0; }   // host reset (hostQueryReset): ready for the submission's next use
    s->npost = 0; s->ntex = 0; s->writes = NULL; s->nwrites = 0; s->done = NULL; s->done_arg = NULL; s->wait_bin = s->sig_bin = VK_NULL_HANDLE;
    pthread_mutex_lock(&g_mu); s->next = g_free; g_free = s; pthread_mutex_unlock(&g_mu);
}
static void sub_open(void) {
    if (g_owned && pthread_equal(g_owner, pthread_self())) { if (g_open) return; }
    else { pthread_mutex_lock(&g_rec_mu); g_owner = pthread_self(); g_owned = 1; }
    if (g_open) return;
    g_open = sub_new();
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
    vkBeginCommandBuffer(g_open->cb, &bi);
    vkr_exec_sub_begin();
}
VkCommandBuffer vkr_cb(void) { if (!g_open) sub_open(); return g_open->cb; }
uint64_t vkr_fence_next(void) { pthread_mutex_lock(&g_mu); uint64_t f = g_last + 1; pthread_mutex_unlock(&g_mu); return f; }

static uint64_t sub_close(void) {
    uint64_t fence;
    if (!g_open) {   // nothing recorded: the fence of an empty submission, completed as soon as everything before it
        pthread_mutex_lock(&g_mu); fence = g_last; pthread_mutex_unlock(&g_mu);
    } else {
        vkr_exec_sub_end();
        vkr_sub *s = g_open; g_open = NULL;
        vkEndCommandBuffer(s->cb);
        s->writes = vkr_pool_take_writes(&s->nwrites);
        // the copy backing: every earlier submission completed before the pools are refilled from guest memory, so none of them reads or writes the pools meanwhile
        if (vkr_pools_copying()) { pthread_mutex_lock(&g_mu); uint64_t prev = g_last; pthread_mutex_unlock(&g_mu); vkr_wait_fence(prev); vkr_pools_before_submit(); }
        pthread_mutex_lock(&g_mu);
        fence = s->fence = ++g_last;
        uint64_t gate = g_gate_value;
        VkSemaphoreSubmitInfo sig[2] = {{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, NULL, g_tl, fence, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0},
                                        {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, NULL, s->sig_bin, 0, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0}};
        VkSemaphoreSubmitInfo wait[2]; uint32_t nwait = 0;
        if (gate) wait[nwait++] = (VkSemaphoreSubmitInfo){VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, NULL, g_gate, gate, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0};
        if (s->wait_bin) wait[nwait++] = (VkSemaphoreSubmitInfo){VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, NULL, s->wait_bin, 0, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0};
        VkCommandBufferSubmitInfo cbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, NULL, s->cb, 0};
        VkSubmitInfo2 si = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2, NULL, 0, nwait, wait, 1, &cbi, s->sig_bin ? 2u : 1u, sig};
        pthread_mutex_lock(&g_queue_mu);
        VkResult r = vkQueueSubmit2(g_vk.queue, 1, &si, VK_NULL_HANDLE);
        pthread_mutex_unlock(&g_queue_mu);
        if (r) VKR_LOG("[RED] [vk] vkQueueSubmit2: %d (fence %llu)", r, (unsigned long long)fence);
        for (uint32_t i = 0; i < s->ntex; i++) { vkr_tex *x = vkr_tex_by_serial(s->tex[i]); if (x) x->last_fence = fence; }
        if (g_pend_tail) g_pend_tail->next = s; else g_pend_head = s;
        g_pend_tail = s;
        pthread_cond_broadcast(&g_cv);
        pthread_mutex_unlock(&g_mu);
    }
    if (g_owned && pthread_equal(g_owner, pthread_self())) { g_owned = 0; pthread_mutex_unlock(&g_rec_mu); }
    return fence;
}

// The queue idle: what a present waits for (its semaphore) has no fence, so a swapchain's semaphores are destroyed only after this (a resize, a lost surface: rare)
void vkr_queue_idle(void) { pthread_mutex_lock(&g_queue_mu); vkQueueWaitIdle(g_vk.queue); pthread_mutex_unlock(&g_queue_mu); }

// ---------- the completion thread ----------
static void run_post(vkr_sub *s) {
    if (s->writes) vkr_pool_writes_done(s->writes, s->nwrites);
    uint64_t ts = nvn_timestamp_from_ns(guest_ns());
    for (uint32_t i = 0; i < s->npost; i++) {
        post_op *o = &s->post[i];
        // an NVN queue's counters (vkr.h VKR_C_*: NVN zeroes one at ResetCounter, every counted draw adds to it); the completion thread only, so in submission order
        if (o->kind == VKR_Q_SEGMENT) {
            // an occlusion query's one result; a transform feedback stream query's two (primitives written, needed); a statistics query's one per bit of g_vk.stat_bits, lowest first
            uint64_t n[VKR_NSTATS] = {0};
            VkResult r = vkGetQueryPoolResults(g_vk.dev, (VkQueryPool)(uintptr_t)o->addr, o->v, 1, sizeof n, n, sizeof n, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
            if (r) VKR_RED_ONCE("a query's result: %d", r);
            else if (o->which == VKR_C_STAT0) {
                for (int i = 0; i < VKR_NSTATS; i++) {
                    uint32_t b = vkr_stat_bit[i];
                    if (b & g_vk.stat_bits) o->ctr[VKR_C_STAT0 + i] += n[__builtin_popcount(g_vk.stat_bits & (b - 1))];
                }
                o->ctr[VKR_C_PRIM_GEN] += n[__builtin_popcount(g_vk.stat_bits & (VK_QUERY_PIPELINE_STATISTIC_CLIPPING_INVOCATIONS_BIT - 1))];
            } else o->ctr[o->which] += n[0];
        } else if (o->kind == VKR_Q_ZERO) o->ctr[o->which] = 0;
        else if (o->kind == VKR_Q_REPORT) { uint64_t rec[2] = {o->ctr[o->which], ts}; memcpy((void *)(uintptr_t)o->addr, rec, 16); }
        else if (o->kind == 0) {
            _Atomic uint32_t *w = (_Atomic uint32_t *)o->val;
            if (o->mode == 1) atomic_fetch_add_explicit(w, o->v, memory_order_release); else atomic_store_explicit(w, o->v, memory_order_release);
        } else {
            uint64_t rec[2] = {o->value, ts};
            if (o->kind == 2) memcpy((void *)(uintptr_t)(o->addr + 8), &ts, 8);
            else memcpy((void *)(uintptr_t)o->addr, rec, 16);
        }
    }
    if (s->done) s->done(s->done_arg);
}
static void collect_dead(uint64_t done) {
    pthread_mutex_lock(&g_mu);
    dead_buf **p = &g_dead_bufs, *free_list = NULL;
    while (*p) { dead_buf *d = *p; if (d->fence <= done) { *p = d->next; d->next = free_list; free_list = d; } else p = &d->next; }
    pthread_mutex_unlock(&g_mu);
    while (free_list) { dead_buf *d = free_list; free_list = d->next; if (d->b) vkDestroyBuffer(g_vk.dev, d->b, NULL); if (d->m) vkFreeMemory(g_vk.dev, d->m, NULL); free(d->host); free(d); }
    vkr_tex_collect(done);
}
// Each submission in order: its completion's effects, then what it held is released and its pools reset, and only then is its fence published. Every Vulkan call made for a
// submission is over once its fence is: a thread that waited for the fence (the process's exit among them) never races this thread's calls for it
static void *completion_thread(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_mu);
        while (!g_pend_head && !g_stop) pthread_cond_wait(&g_cv, &g_mu);
        vkr_sub *s = g_pend_head;
        pthread_mutex_unlock(&g_mu);
        if (!s) break;   // stopping, and nothing left in flight
        VkSemaphoreWaitInfo wi = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, NULL, 0, 1, &g_tl, &s->fence};
        VkResult r;
        int abandon = 0;
        while ((r = vkWaitSemaphores(g_vk.dev, &wi, 1000000000ull)) == VK_TIMEOUT) { pthread_mutex_lock(&g_mu); abandon = g_stop; pthread_mutex_unlock(&g_mu); if (abandon) break; }
        if (abandon) break;   // exiting while a submission does not complete: no more Vulkan calls from this thread
        if (r) VKR_LOG("[RED] [vk] waiting for submission %llu: %d (device lost?)", (unsigned long long)s->fence, r);
        run_post(s);
        collect_dead(s->fence);
        pthread_mutex_lock(&g_mu);
        g_pend_head = s->next; if (!g_pend_head) g_pend_tail = NULL;
        pthread_mutex_unlock(&g_mu);
        uint64_t fence = s->fence;
        sub_recycle(s);   // s goes back to the free list here: not touched after
        pthread_mutex_lock(&g_mu);
        atomic_store(&g_done, fence);
        pthread_cond_broadcast(&g_cv);
        pthread_mutex_unlock(&g_mu);
    }
    pthread_mutex_lock(&g_mu); g_thread_done = 1; pthread_cond_broadcast(&g_cv); pthread_mutex_unlock(&g_mu);
    return NULL;
}

// ---------- what a submission keeps until it completes ----------
VkDescriptorSet vkr_desc_alloc(VkDescriptorSetLayout l) {
    vkr_sub *s = g_open; if (!s) { vkr_cb(); s = g_open; }
    for (int tries = 0; tries < 2; tries++) {
        if (s->dcur) {
            VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, s->dcur, 1, &l};
            VkDescriptorSet d;
            VkResult r = vkAllocateDescriptorSets(g_vk.dev, &ai, &d);
            if (!r) return d;
            // the next pool of the list, or a new one
            uint32_t i = 0; while (i < s->dp.n && s->dp.p[i] != s->dcur) i++;
            if (i + 1 < s->dp.n) { s->dcur = s->dp.p[i + 1]; tries--; continue; }
        }
        VkDescriptorPoolSize sz[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2048}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1024}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2048},
                                     {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1024}, {VK_DESCRIPTOR_TYPE_SAMPLER, 1024}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 256},
                                     {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 256}, {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 256}};
        VkDescriptorPoolCreateInfo ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 512, sizeof sz / sizeof *sz, sz};
        VkDescriptorPool p;
        if (vkCreateDescriptorPool(g_vk.dev, &ci, NULL, &p)) break;
        if (s->dp.n == s->dp.cap) { s->dp.cap = s->dp.cap ? 2 * s->dp.cap : 4; s->dp.p = realloc(s->dp.p, s->dp.cap * sizeof *s->dp.p); }
        s->dp.p[s->dp.n++] = p; s->dcur = p;
    }
    VKR_RED_ONCE("descriptor set allocation failed");
    return VK_NULL_HANDLE;
}
int vkr_scratch(VkDeviceSize n, VkDeviceSize align, VkBuffer *buf, VkDeviceSize *off, void **map) {
    vkr_sub *s = g_open; if (!s) { vkr_cb(); s = g_open; }
    if (align < 16) align = 16;
    VkDeviceSize at = (s->scr_at + align - 1) & ~(align - 1);
    if (!s->nscr || at + n > s->scr[s->nscr - 1].size) {
        VkDeviceSize sz = n > (4u << 20) ? n : (4u << 20);
        if (s->nscr == s->cscr) { s->cscr = s->cscr ? 2 * s->cscr : 4; s->scr = realloc(s->scr, s->cscr * sizeof *s->scr); }
        if (s->nscr && !s->scr_at && s->scr[s->nscr - 1].size < n) { vkr_buffer_drop(&s->scr[--s->nscr]); }   // the kept first block is too small
        if (!vkr_buffer_make(&s->scr[s->nscr], sz, VKR_BUF_ALL, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) return 0;
        s->nscr++; at = 0;
    }
    vkr_buffer *b = &s->scr[s->nscr - 1];
    *buf = b->buf; *off = at; *map = (uint8_t *)b->map + at; s->scr_at = at + n;
    return 1;
}
static post_op *post_add(void) {
    vkr_sub *s = g_open; if (!s) { vkr_cb(); s = g_open; }
    if (s->npost == s->cpost) { s->cpost = s->cpost ? 2 * s->cpost : 16; s->post = realloc(s->post, s->cpost * sizeof *s->post); }
    return memset(&s->post[s->npost++], 0, sizeof *s->post);
}
void vkr_sub_post_event(volatile uint32_t *val, uint32_t mode, uint32_t v) { post_op *o = post_add(); o->kind = 0; o->val = val; o->mode = mode; o->v = v; }
void vkr_sub_post_counter(uint64_t addr, uint64_t value, int timestamp_only) { post_op *o = post_add(); o->kind = timestamp_only ? 2 : 1; o->addr = addr; o->value = value; }
void vkr_sub_post_query(int kind, uint64_t *counters, int which, VkQueryPool pool, uint32_t idx, uint64_t addr) {
    post_op *o = post_add(); o->kind = kind; o->v = idx; o->ctr = counters; o->which = which; o->addr = kind == VKR_Q_SEGMENT ? (uint64_t)(uintptr_t)pool : addr;
}
enum { SUB_QUERIES = 4096 };
int vkr_sub_query(int k, VkQueryPool *pool, uint32_t *idx) {
    vkr_sub *s = g_open; if (!s) { vkr_cb(); s = g_open; }
    if (!g_vk.host_query_reset) { VKR_RED_ONCE("queries need hostQueryReset: SAMPLES_PASSED and transform feedback counters report 0"); return 0; }
    if (!s->qpool[k]) {
        VkQueryPoolCreateInfo ci = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, k == VKR_QP_XFB ? VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT : k == VKR_QP_STAT ? VK_QUERY_TYPE_PIPELINE_STATISTICS :
                                    VK_QUERY_TYPE_OCCLUSION, SUB_QUERIES, k == VKR_QP_STAT ? g_vk.stat_bits : 0};
        if (vkCreateQueryPool(g_vk.dev, &ci, NULL, &s->qpool[k])) { s->qpool[k] = VK_NULL_HANDLE; VKR_RED_ONCE("vkCreateQueryPool (kind %d) failed: its counter reports 0", k); return 0; }
        vkResetQueryPool(g_vk.dev, s->qpool[k], 0, SUB_QUERIES);
    }
    if (s->qn[k] >= SUB_QUERIES) { VKR_RED_ONCE("more than %d query segments of kind %d in one submission: later draws are not counted", SUB_QUERIES, k); return 0; }
    *pool = s->qpool[k]; *idx = s->qn[k]++;
    return 1;
}
void vkr_sub_hold_tex(vkr_tex *x) {
    vkr_sub *s = g_open; if (!s) return;
    for (uint32_t i = s->ntex; i-- > 0 && i + 8 >= s->ntex; ) if (s->tex[i] == x->serial) return;   // the last few: a texture used draw after draw
    if (s->ntex == s->ctex) { s->ctex = s->ctex ? 2 * s->ctex : 32; s->tex = realloc(s->tex, s->ctex * sizeof *s->tex); }
    s->tex[s->ntex++] = x->serial;
}
static void defer(VkBuffer b, VkDeviceMemory m, void *host) {
    dead_buf *d = calloc(1, sizeof *d); d->b = b; d->m = m; d->host = host;
    pthread_mutex_lock(&g_mu);
    d->fence = g_last + 1;   // the open submission (or the next one) may still use it: after it, or at once when nothing is in flight
    int now = !g_open && atomic_load(&g_done) >= g_last;
    if (!now) { d->next = g_dead_bufs; g_dead_bufs = d; }
    pthread_mutex_unlock(&g_mu);
    if (now) { if (b) vkDestroyBuffer(g_vk.dev, b, NULL); if (m) vkFreeMemory(g_vk.dev, m, NULL); free(host); free(d); }
}
void vkr_defer_destroy_buffer(VkBuffer b, VkDeviceMemory m) { if (b || m) defer(b, m, NULL); }
// Host memory the completion thread may still write for submissions in flight (a forgotten queue's counters): freed after them. It opens no submission, so any thread may call it
// (mtl_queue_forget runs on the thread that finalizes the queue, under the submission lock)
void vkr_defer_free(void *p) { if (p) defer(VK_NULL_HANDLE, VK_NULL_HANDLE, p); }

// ---------- the interface ----------
void mtl_sub_begin(void) { if (vkr_init() && g_up) sub_open(); }
uint64_t mtl_sub_commit(void) {
    if (!g_up) { pthread_mutex_lock(&g_mu); uint64_t f = ++g_last; atomic_store(&g_done, f); pthread_mutex_unlock(&g_mu); return f; }
    if (!g_open) sub_open();   // an empty submission still takes a fence of its own, ordered after the ones before
    return sub_close();
}
void mtl_sub_ready(uint64_t ns) { (void)ns; VKR_PARTIAL("mtl_sub_ready", "counter timestamps are taken at completion, not at the submission's GPU start"); }
void mtl_sub_event(volatile uint32_t *val, uint32_t mode, uint32_t v) { vkr_sub_post_event(val, mode, v); }
void mtl_sub_counter(uint64_t addr, uint32_t type) {   // the counters made with queries go through vkr_exec.c (VKR_Q_REPORT): here timestamps, and the ones the device cannot count
    if (type != NVN_COUNTER_TYPE_TIMESTAMP && type != 0x10)
        VKR_RED_ONCE("counter type %u reports 0 (%s)", type, type == 0xF ? "ZCULL_STATS: no Vulkan equivalent" : type == 9 ? "TESS_EVALUATION_SHADER_PRIMITIVES: no Vulkan statistic" :
                     type == 0xE ? "no transform feedback queries on this device" : "no pipelineStatisticsQuery on this device, or its stage");
    vkr_sub_post_counter(addr, 0, 0);
}
void mtl_sub_report_value(uint64_t addr, uint32_t v) { vkr_sub_post_counter(addr, v, 0); }
uint64_t vkr_completed(void) { return atomic_load(&g_done); }
uint64_t mtl_completed_fence(void) { return atomic_load(&g_done); }
uint64_t mtl_last_fence(void) { pthread_mutex_lock(&g_mu); uint64_t f = g_last; pthread_mutex_unlock(&g_mu); return f; }
static int wait_until(uint64_t fence, uint64_t timeout_ns) {
    if (atomic_load(&g_done) >= fence) return 1;
    if (!timeout_ns) return 0;
    struct timespec dl; clock_gettime(CLOCK_REALTIME, &dl);
    if (timeout_ns != UINT64_MAX) { uint64_t ns = (uint64_t)dl.tv_nsec + timeout_ns % 1000000000ull; dl.tv_sec += (time_t)(timeout_ns / 1000000000ull + ns / 1000000000ull); dl.tv_nsec = (long)(ns % 1000000000ull); }
    pthread_mutex_lock(&g_mu);
    int ok = 1;
    while (atomic_load(&g_done) < fence) {
        if (fence > g_last && !g_open) { VKR_RED_ONCE("a wait for fence %llu, which no submission will reach (last %llu)", (unsigned long long)fence, (unsigned long long)g_last); ok = 0; break; }
        if (timeout_ns == UINT64_MAX) pthread_cond_wait(&g_cv, &g_mu);
        else if (pthread_cond_timedwait(&g_cv, &g_mu, &dl) == ETIMEDOUT) { ok = atomic_load(&g_done) >= fence; break; }
    }
    pthread_mutex_unlock(&g_mu);
    return ok;
}
void vkr_wait_fence(uint64_t f) { wait_until(f, UINT64_MAX); }
int mtl_wait(uint64_t fence, uint64_t timeout_ns) { return wait_until(fence, timeout_ns); }
int mtl_wait_acq(uint64_t fence, uint64_t timeout_ns) { return wait_until(fence, timeout_ns); }
void mtl_finish(void) { vkr_wait_fence(mtl_last_fence()); }
void mtl_drain(void) { mtl_finish(); }
void mtl_suspend_drain(void) { mtl_finish(); }

void vkr_test_gate(uint64_t value) { pthread_mutex_lock(&g_mu); g_gate_value = value; pthread_mutex_unlock(&g_mu); }
void vkr_test_gate_open(uint64_t value) {
    VkSemaphoreSignalInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, NULL, g_gate, value};
    vkSignalSemaphore(g_vk.dev, &si);
}

// ---------- images read back ----------
// The bytes of a region of one level of a texture the GPU wrote, read in a submission of its own: rows of row bytes, layers img bytes apart (mtl_read_texels)
uint64_t vkr_readback_image(vkr_tex *x, unsigned level, unsigned layer0, const NVNcopyRegion *r, uint8_t *dst, size_t row, size_t img) {
    int bw = 1, bh = 1, bpb = nvn_fmt_bpb(x->t.d.format, &bw, &bh);
    const vkr_format *e = vkr_fmt(x->t.d.format);
    if (!bpb || !e || x->fmt != e->tex || e->upload) { VKR_RED_ONCE("reading back a texture of format %#x (%s) on its substitute format is not written", x->t.d.format, e ? e->name : "?"); return 0; }
    if (x->aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) { VKR_RED_ONCE("reading back a packed depth-stencil texture is not written"); return 0; }
    int is3d = x->t.d.target == NVN_TEXTURE_TARGET_3D, nz = r->depth ? r->depth : 1;
    size_t wb = (size_t)((r->width + bw - 1) / bw) * bpb, hb = (size_t)((r->height + bh - 1) / bh);
    if (!row) row = wb;
    if (!img) img = row * hb;
    vkr_buffer rb;
    if (!vkr_buffer_make(&rb, wb * hb * nz, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) return 0;
    sub_open();
    VkCommandBuffer cb = g_open->cb;
    vkr_exec_end_pass();
    vkr_tex_use(cb, x, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy c = {0, 0, 0, {x->aspect, level, is3d ? 0 : layer0 + (uint32_t)r->zoffset, is3d ? 1 : (uint32_t)nz},
                           {r->xoffset, r->yoffset, is3d ? r->zoffset : 0}, {(uint32_t)r->width, (uint32_t)r->height, is3d ? (uint32_t)nz : 1}};
    vkCmdCopyImageToBuffer(cb, x->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb.buf, 1, &c);
    vkr_barrier_all(cb);
    uint64_t f = sub_close();
    vkr_wait_fence(f);
    for (int z = 0; z < nz; z++) for (size_t y = 0; y < hb; y++) memcpy(dst + (size_t)z * img + y * row, (uint8_t *)rb.map + ((size_t)z * hb + y) * wb, wb);
    vkr_buffer_drop(&rb);
    return f;
}

// ---------- present: into host memory (the offscreen screen) ----------
static pthread_mutex_t g_scr_mu = PTHREAD_MUTEX_INITIALIZER;
static uint8_t *g_scr; static uint32_t g_scr_w, g_scr_h; static uint64_t g_scr_frame, g_scr_count;
static uint64_t g_frame;
typedef char shot_path[1024];
typedef struct { vkr_buffer b; uint32_t w, h; VkFormat f; int flip; uint64_t frame; shot_path *shots; int nshots; } present_job;
// DM_CTL "shot <path>" (dm_gfx_shot_at): a request names the k-th present from now, counted as nvn_mtl.m counts them (every mtl_present); the present it falls due at reads its
// picture back (the swapchain image with a surface, else the offscreen copy) and its completion writes the file
enum { SHOTQ_MAX = 8 };
static struct { uint64_t at; shot_path path; } g_shotq[SHOTQ_MAX];
static int g_nshotq; static uint64_t g_present_n;   // under g_scr_mu
void dm_gfx_shot_at(long k, const char *path) {
    pthread_mutex_lock(&g_scr_mu);
    if (g_nshotq < SHOTQ_MAX) { g_shotq[g_nshotq].at = g_present_n + (uint64_t)(k > 0 ? k : 0); snprintf(g_shotq[g_nshotq].path, sizeof g_shotq[0].path, "%s", path); g_nshotq++; }
    else VKR_LOG("[RED] [vk] more than %d screenshot requests; dropping %s", SHOTQ_MAX, path);
    pthread_mutex_unlock(&g_scr_mu);
}
static int shots_due(shot_path **out) {   // counts this present and takes the requests due at it (*out: malloc'd, the caller's)
    pthread_mutex_lock(&g_scr_mu);
    uint64_t n = ++g_present_n; int k = 0; *out = NULL;
    for (int i = 0; i < g_nshotq;) {
        if (n < g_shotq[i].at) { i++; continue; }
        shot_path *o = realloc(*out, (size_t)(k + 1) * sizeof *o);
        if (o) { *out = o; memcpy(o[k++], g_shotq[i].path, sizeof *o); }
        g_shotq[i] = g_shotq[--g_nshotq];
    }
    pthread_mutex_unlock(&g_scr_mu);
    return k;
}
static void shots_fail(shot_path *p, int n, const char *why) {
    for (int i = 0; i < n; i++) VKR_LOG("[RED] [vk] DM_CTL shot %s not written: %s", p[i], why);
    free(p);
}
static float half_to_float(uint16_t h) {
    uint32_t s = (uint32_t)(h >> 15) << 31, e = h >> 10 & 31, m = h & 0x3ff, v;
    if (!e) { if (!m) v = s; else { e = 113; while (!(m & 0x400)) { m <<= 1; e--; } v = s | e << 23 | (m & 0x3ff) << 13; } }
    else if (e == 31) v = s | 0x7f800000u | m << 13;
    else v = s | (e + 112) << 23 | m << 13;
    float f; memcpy(&f, &v, 4); return f;
}
static uint8_t unorm8(float f) { return f <= 0.f ? 0 : f >= 1.f ? 255 : (uint8_t)(f * 255.f + 0.5f); }
static void shot_maybe(const uint8_t *rgba, uint32_t w, uint32_t h, uint64_t frame);
static void present_done(void *arg) {
    present_job *j = arg;
    uint8_t *out = malloc((size_t)j->w * j->h * 4);
    const uint8_t *src = j->b.map;
    for (uint32_t y = 0; y < j->h; y++) {
        uint32_t sy = j->flip ? j->h - 1 - y : y;
        for (uint32_t x = 0; x < j->w; x++) {
            uint8_t *o = out + ((size_t)y * j->w + x) * 4;
            if (j->f == VK_FORMAT_R16G16B16A16_SFLOAT) {
                const uint16_t *p = (const uint16_t *)(src + ((size_t)sy * j->w + x) * 8);
                for (int c = 0; c < 4; c++) o[c] = unorm8(half_to_float(p[c]));
            } else {
                const uint8_t *p = src + ((size_t)sy * j->w + x) * 4;
                int bgra = j->f == VK_FORMAT_B8G8R8A8_UNORM || j->f == VK_FORMAT_B8G8R8A8_SRGB;
                o[0] = p[bgra ? 2 : 0]; o[1] = p[1]; o[2] = p[bgra ? 0 : 2]; o[3] = p[3];
            }
        }
    }
    pthread_mutex_lock(&g_scr_mu);
    free(g_scr); g_scr = out; g_scr_w = j->w; g_scr_h = j->h; g_scr_frame = j->frame; g_scr_count++;
    pthread_mutex_unlock(&g_scr_mu);
    shot_maybe(out, j->w, j->h, j->frame);
    for (int i = 0; i < j->nshots; i++) {
        size_t n = strlen(j->shots[i]);
        int ok = n > 4 && !strcmp(j->shots[i] + n - 4, ".ppm") ? vkr_write_ppm(j->shots[i], out, j->w, j->h, (size_t)j->w * 4) : vkr_write_png(j->shots[i], out, j->w, j->h, (size_t)j->w * 4);
        VKR_LOG("[vk] DM_CTL shot: frame %llu %s %s (%ux%u)", (unsigned long long)j->frame, ok ? "saved as" : "[RED] could not be saved as", j->shots[i], j->w, j->h);
    }
    free(j->shots);
    vkr_buffer_drop(&j->b);   // only its own submission used it, and that has completed (its fence is published after this)
    free(j);
}
static int screen_bpp(VkFormat f) {
    return f == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : (f == VK_FORMAT_R8G8B8A8_UNORM || f == VK_FORMAT_R8G8B8A8_SRGB || f == VK_FORMAT_B8G8R8A8_UNORM || f == VK_FORMAT_B8G8R8A8_SRGB || f == VK_FORMAT_A2B10G10R10_UNORM_PACK32) ? 4 : 0;
}
// With a surface (vkr_present.c): the texture is copied into a swapchain image and presented; the offscreen screen gets that image too when a test or DM_NVN_SHOT asks.
// Without one: the offscreen present, a copy into host memory (vkr_screen)
uint64_t mtl_present(const tex_t *t, double period_s, const int crop[4], unsigned flags, uint64_t *copy) {
    VKR_PARTIAL("mtl_present", "a swapchain on the front end's surface, else offscreen (vkr_screen); no HDR; pacing past one refresh by waiting before the acquire");
    if (copy) *copy = 0;
    shot_path *due; int ndue = shots_due(&due);
    if (!vkr_init() || !g_up) { if (ndue) shots_fail(due, ndue, "there is no Vulkan device"); return mtl_sub_commit(); }
    vkr_tex *x = vkr_tex_get(t);
    if (x) vkr_present_shape_note(x->t.d.width, x->t.d.height, crop);
    if (flags & PRESENT_VI_HDR) VKR_RED_ONCE("HDR presents are shown as SDR");
    VkFormat f = x ? x->fmt : VK_FORMAT_UNDEFINED;
    int flip = (flags & PRESENT_ORIGIN_LL) != 0;
    if (x && vkr_present_has_surface()) {
        vkr_swap_frame sf;
        if (!vkr_swap_acquire(&sf, f, period_s)) {   // no image to present to (a minimized window, a failed acquire): the frame is dropped
            if (ndue) shots_fail(due, ndue, "the frame was dropped (no swapchain image)");
            return mtl_sub_commit();
        }
        const char *shot = getenv("DM_NVN_SHOT");
        int rb = sf.readback && (vkr_present_wants_readback() || (shot && *shot) || ndue) && screen_bpp(sf.fmt) == 4;
        present_job *j = NULL;
        if (rb) {
            j = calloc(1, sizeof *j); j->w = sf.w; j->h = sf.h; j->f = sf.fmt; j->flip = 0; j->frame = g_frame;
            if (!vkr_buffer_make(&j->b, (VkDeviceSize)j->w * j->h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) { free(j); j = NULL; rb = 0; }
        }
        if (j) { j->shots = due; j->nshots = ndue; }
        else if (ndue) shots_fail(due, ndue, "the swapchain image cannot be read back (no transfer-source use, or not 8 bits a channel)");
        sub_open();
        VkCommandBuffer cb = g_open->cb;
        vkr_exec_end_pass();
        vkr_barrier_all(cb);
        vkr_tex_use(cb, x, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        vkr_swap_record(cb, &sf, x, crop, flip, rb);
        if (rb) {
            VkBufferImageCopy c = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {j->w, j->h, 1}};
            vkCmdCopyImageToBuffer(cb, sf.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, j->b.buf, 1, &c);
            vkr_swap_finish_layout(cb, &sf);
            vkr_barrier_all(cb);
            g_open->done = present_done; g_open->done_arg = j;
        }
        g_open->wait_bin = sf.wait; g_open->sig_bin = sf.signal;
        uint64_t fence = sub_close();
        vkr_swap_present(&sf, fence, &g_queue_mu);
        return fence;
    }
    int32_t r[4];
    if (x && !vkr_present_crop(x->t.d.width, x->t.d.height, crop, r)) { if (ndue) shots_fail(due, ndue, "the crop rectangle is empty"); return mtl_sub_commit(); }
    int bpp = screen_bpp(f);
    if (f == VK_FORMAT_A2B10G10R10_UNORM_PACK32) VKR_RED_ONCE("an RGB10A2 window is shown as if it were RGBA8");
    if (!x || !bpp) {
        if (x) VKR_RED_ONCE("presenting a window texture of Vulkan format %d is not written", f);
        if (ndue) shots_fail(due, ndue, "the window texture has no picture to read");
        return mtl_sub_commit();
    }
    if (x && crop && (crop[2] || crop[3])) VKR_RED_ONCE("the offscreen present shows the crop rectangle at its own size (no picture shape: that is the swapchain's)");
    present_job *j = calloc(1, sizeof *j);
    j->w = (uint32_t)r[2]; j->h = (uint32_t)r[3]; j->f = f; j->flip = flip; j->frame = g_frame;
    if (!vkr_buffer_make(&j->b, (VkDeviceSize)j->w * j->h * bpp, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
        free(j); if (ndue) shots_fail(due, ndue, "no host-visible buffer for the readback");
        return mtl_sub_commit();
    }
    j->shots = due; j->nshots = ndue;
    sub_open();
    VkCommandBuffer cb = g_open->cb;
    vkr_exec_end_pass();
    vkr_tex_use(cb, x, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy c = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {r[0], r[1], 0}, {j->w, j->h, 1}};
    vkCmdCopyImageToBuffer(cb, x->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, j->b.buf, 1, &c);
    vkr_barrier_all(cb);
    g_open->done = present_done; g_open->done_arg = j;
    return sub_close();
}
int vkr_screen(uint8_t **rgba, uint32_t *w, uint32_t *h, uint64_t *frame, uint64_t *count) {
    pthread_mutex_lock(&g_scr_mu);
    int ok = g_scr != NULL;
    if (ok && rgba) { *rgba = malloc((size_t)g_scr_w * g_scr_h * 4); memcpy(*rgba, g_scr, (size_t)g_scr_w * g_scr_h * 4); }
    if (w) *w = g_scr_w;
    if (h) *h = g_scr_h;
    if (frame) *frame = g_scr_frame;
    if (count) *count = g_scr_count;
    pthread_mutex_unlock(&g_scr_mu);
    return ok;
}
void mtl_present_wait(uint64_t ticket) { vkr_wait_fence(ticket); }
void mtl_present_wait_texture(uint64_t ticket, uint64_t copy) { (void)copy; vkr_wait_fence(ticket); }
int mtl_present_texture_ready(uint64_t ticket, uint64_t copy) { (void)copy; return atomic_load(&g_done) >= ticket; }
int mtl_present_wait_timeout(uint64_t ticket, uint64_t timeout_ns) { return wait_until(ticket, timeout_ns); }
void mtl_present_flush(void) { mtl_finish(); }
// A present's ticket is its submission's fence (mtl_present), handed on when that submission completed: with a surface its vkQueuePresentKHR is queued by then (vkr_swap_present),
// without one its picture is the offscreen screen
void mtl_present_progress(uint64_t *queued, uint64_t *done) { *queued = mtl_last_fence(); *done = mtl_completed_fence(); }
void mtl_set_frame(uint64_t f) { g_frame = f; }

// DM_NVN_SHOT=<frame>[,<frame>...]:<path>: the presented picture of those frames (%d in the path = the frame), PNG, or PPM when the path ends in .ppm
static void shot_maybe(const uint8_t *rgba, uint32_t w, uint32_t h, uint64_t frame) {
    const char *e = getenv("DM_NVN_SHOT");
    if (!e || !*e) return;
    const char *colon = strchr(e, ':');
    if (!colon) { VKR_RED_ONCE("DM_NVN_SHOT=%s has no ':<path>'", e); return; }
    int hit = 0;
    for (const char *p = e; p < colon; ) { char *end; unsigned long long v = strtoull(p, &end, 10); if (end == p) break; if (v == frame) hit = 1; p = *end == ',' ? end + 1 : end; if (p == end) break; }
    if (!hit) return;
    char path[1024]; size_t o = 0;   // %d = the frame number (not handed to printf: the path is the user's text)
    for (const char *p = colon + 1; *p && o < sizeof path - 24; p++) {
        if (p[0] == '%' && p[1] == 'd') { o += (size_t)snprintf(path + o, sizeof path - o, "%llu", (unsigned long long)frame); p++; }
        else path[o++] = *p;
    }
    path[o] = 0;
    size_t n = strlen(path);
    int ok = n > 4 && !strcmp(path + n - 4, ".ppm") ? vkr_write_ppm(path, rgba, w, h, (size_t)w * 4) : vkr_write_png(path, rgba, w, h, (size_t)w * 4);
    VKR_LOG("[vk] DM_NVN_SHOT: frame %llu %s %s (%ux%u)", (unsigned long long)frame, ok ? "saved as" : "[RED] could not be saved as", path, w, h);
}
