// The queue, fences, semaphores, events and queries. Every queue the guest gets is the shared device's one queue; this layer's uses of it (the guest's submissions and waits,
// the acquires' and presents' own submissions) are serialized by g_vkp_qmu, and each submission ends with a batch that signals the layer's timeline semaphore with the next
// value, so "the work up to here completed" is one number (vkp_done_value).
// The copy backing (vkp_mem.c): before a guest submission, once every earlier one completed, the GPU's writes are merged into the guest's pages and the pages copied in; and
// wherever the guest can learn that work completed (a fence it waits for or reads, an idle wait, an event or a query result read) the writes are merged first (vkp_observe).
#include "vkp.h"
#include <alloca.h>

pthread_mutex_t g_vkp_qmu = PTHREAD_MUTEX_INITIALIZER;
static VkSemaphore g_tl;
static uint64_t g_last;              // the value of the last submission (under g_vkp_qmu)
static _Atomic uint64_t g_last_seen; // the same, read without the lock
static uint64_t g_synced;            // copy backing: merged up to this value (under g_obs_mu)
static pthread_mutex_t g_obs_mu = PTHREAD_MUTEX_INITIALIZER;

static void tl_once(void) {
    VkSemaphoreTypeCreateInfo ti = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, NULL, VK_SEMAPHORE_TYPE_TIMELINE, 0};
    VkSemaphoreCreateInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &ti, 0};
    if (VP.vkCreateSemaphore(g_vk.dev, &si, NULL, &g_tl)) VKP_LOG("[RED] [vkp] no timeline semaphore: completion is not tracked");
}
static void tl_init(void) { static pthread_once_t once = PTHREAD_ONCE_INIT; pthread_once(&once, tl_once); }

uint64_t vkp_last_value(void) { return atomic_load(&g_last_seen); }
uint64_t vkp_done_value(void) { tl_init(); uint64_t v = 0; if (g_tl) VP.vkGetSemaphoreCounterValue(g_vk.dev, g_tl, &v); return v; }
void vkp_wait_value(uint64_t v) {
    tl_init();
    if (!v || !g_tl) return;
    VkSemaphoreWaitInfo wi = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, NULL, 0, 1, &g_tl, &v};
    VkResult r = VP.vkWaitSemaphores(g_vk.dev, &wi, UINT64_MAX);
    if (r) VKP_RED_ONCE("waiting for the layer's timeline: %d", r);
}
static void merge_out(uint64_t done) {   // g_obs_mu held
    if (done <= g_synced) return;
    vkp_mem_sync_out_all(); g_synced = done;
}
// The guest knows work up to `upto` completed (0 = only what the timeline shows): the timeline is waited to there first, since a driver may report a fence signaled before
// the counter of a semaphore signaled in the same submission reads the new value (lavapipe does)
static void observe_upto(uint64_t upto) {
    if (!vkp_mem_copying()) return;
    if (upto) vkp_wait_value(upto);
    uint64_t v = vkp_done_value();
    if (v < upto) v = upto;
    pthread_mutex_lock(&g_obs_mu); merge_out(v); pthread_mutex_unlock(&g_obs_mu);
}
void vkp_observe(void) { observe_upto(0); }

// ---------- the timeline value each guest fence was last submitted with ----------
typedef struct fence_ent { VkFence f; uint64_t v; struct fence_ent *next; } fence_ent;
enum { FENCE_BUCKETS = 1024 };
static fence_ent *g_fence[FENCE_BUCKETS];
static pthread_mutex_t g_fence_mu = PTHREAD_MUTEX_INITIALIZER;
static unsigned fence_hash(VkFence f) { uint64_t k = (uint64_t)(uintptr_t)f; k ^= k >> 29; k *= 0xbf58476d1ce4e5b9ull; k ^= k >> 32; return (unsigned)(k & (FENCE_BUCKETS - 1)); }
static void fence_note(VkFence f, uint64_t v) {
    if (!f) return;
    pthread_mutex_lock(&g_fence_mu);
    fence_ent *e = g_fence[fence_hash(f)];
    while (e && e->f != f) e = e->next;
    if (!e && (e = calloc(1, sizeof *e))) { e->f = f; e->next = g_fence[fence_hash(f)]; g_fence[fence_hash(f)] = e; }
    if (e) e->v = v;
    pthread_mutex_unlock(&g_fence_mu);
}
static uint64_t fence_value(VkFence f) {
    pthread_mutex_lock(&g_fence_mu);
    fence_ent *e = g_fence[fence_hash(f)];
    while (e && e->f != f) e = e->next;
    uint64_t v = e ? e->v : 0;
    pthread_mutex_unlock(&g_fence_mu);
    return v;
}
static void fence_forget(VkFence f) {
    pthread_mutex_lock(&g_fence_mu);
    for (fence_ent **p = &g_fence[fence_hash(f)]; *p; p = &(*p)->next) if ((*p)->f == f) { fence_ent *e = *p; *p = e->next; free(e); break; }
    pthread_mutex_unlock(&g_fence_mu);
}

// The guest's batches (already unwrapped), then the timeline's: g_vkp_qmu held. guest: the batches are the guest's work (the copy backing copies in before them)
static uint64_t submit_locked(uint32_t n, const VkSubmitInfo *si, VkFence fence, int guest, VkResult *res) {
    tl_init();
    if (guest && vkp_mem_copying()) {   // every earlier submission completed: their writes merged into the pages, then the pages copied in
        vkp_wait_value(g_last);
        pthread_mutex_lock(&g_obs_mu);
        vkp_mem_sync_out_all(); g_synced = g_last;
        vkp_mem_sync_in_all();
        pthread_mutex_unlock(&g_obs_mu);
    }
    uint64_t v = ++g_last;
    VkTimelineSemaphoreSubmitInfo ts = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, NULL, 0, NULL, 1, &v};
    VkSubmitInfo *all = alloca((n + 1) * sizeof *all);
    if (n) memcpy(all, si, n * sizeof *all);
    all[n] = (VkSubmitInfo){VK_STRUCTURE_TYPE_SUBMIT_INFO, &ts, 0, NULL, NULL, 0, NULL, 1, &g_tl};
    VkResult r = VP.vkQueueSubmit(g_vk.queue, n + (g_tl ? 1 : 0), all, fence);
    if (r) { vkr_log("[RED] [vkp] vkQueueSubmit: %d", r); g_last--; v = g_last; }
    else fence_note(fence, v);
    atomic_store(&g_last_seen, g_last);
    if (res) *res = r;
    return v;
}
uint64_t vkp_submit_locked(uint32_t n, const VkSubmitInfo *si, VkFence fence, VkResult *res) { return submit_locked(n, si, fence, 0, res); }

// ---------- the layer's own one-shot command buffers ----------
enum { ONCE_N = 8 };
static pthread_mutex_t g_once_mu = PTHREAD_MUTEX_INITIALIZER;   // held from vkp_once_begin to vkp_once_submit
static VkCommandPool g_once_pool; static VkCommandBuffer g_once_cb[ONCE_N]; static uint64_t g_once_val[ONCE_N]; static unsigned g_once_next, g_once_at;
VkCommandBuffer vkp_once_begin(void) {
    pthread_mutex_lock(&g_once_mu);
    if (!g_once_pool) {
        VkCommandPoolCreateInfo ci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, g_vk.qfam};
        VP.vkCreateCommandPool(g_vk.dev, &ci, NULL, &g_once_pool);
        VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, g_once_pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, ONCE_N};
        VP.vkAllocateCommandBuffers(g_vk.dev, &ai, g_once_cb);
    }
    g_once_at = g_once_next++ % ONCE_N;
    vkp_wait_value(g_once_val[g_once_at]);
    VkCommandBuffer cb = g_once_cb[g_once_at];
    VP.vkResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
    VP.vkBeginCommandBuffer(cb, &bi);
    return cb;
}
uint64_t vkp_once_submit(VkCommandBuffer cb, uint32_t nwait, const VkSemaphore *wait, const VkPipelineStageFlags *stages, uint32_t nsig, const VkSemaphore *sig) {
    VP.vkEndCommandBuffer(cb);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, nwait, wait, stages, 1, &cb, nsig, sig};
    pthread_mutex_lock(&g_vkp_qmu); uint64_t v = submit_locked(1, &si, VK_NULL_HANDLE, 0, NULL); pthread_mutex_unlock(&g_vkp_qmu);
    g_once_val[g_once_at] = v;
    pthread_mutex_unlock(&g_once_mu);
    return v;
}

// ---------- the guest's submissions ----------
VKPB(vkQueueSubmit, OWN, VkResult, VkQueue q, uint32_t n, const VkSubmitInfo *si, VkFence fence) {
    (void)q;
    uint32_t ncb = 0; for (uint32_t i = 0; i < n; i++) ncb += si[i].commandBufferCount;
    VkSubmitInfo *b = n ? malloc(n * sizeof *b) : NULL; VkCommandBuffer *cbs = ncb ? malloc(ncb * sizeof *cbs) : NULL;
    for (uint32_t i = 0, k = 0; i < n; i++) {
        b[i] = si[i]; b[i].pCommandBuffers = cbs + k;
        for (uint32_t j = 0; j < si[i].commandBufferCount; j++) cbs[k++] = VKP_CB(si[i].pCommandBuffers[j]);
    }
    VkResult r;
    pthread_mutex_lock(&g_vkp_qmu); submit_locked(n, b, fence, 1, &r); pthread_mutex_unlock(&g_vkp_qmu);
    free(b); free(cbs);
    return r;
}
VKPB(vkQueueBindSparse, TODO, VkResult, VkQueue q, uint32_t n, const VkBindSparseInfo *bi, VkFence f) {
    (void)q; (void)n; (void)bi; (void)f; vkp_todo("vkQueueBindSparse", "no sparse residency is reported, so a game should not call it"); return VK_ERROR_FEATURE_NOT_PRESENT;
}
VKPB(vkQueueWaitIdle, OWN, VkResult, VkQueue q) {
    (void)q; pthread_mutex_lock(&g_vkp_qmu); VkResult r = VP.vkQueueWaitIdle(g_vk.queue); uint64_t v = g_last; pthread_mutex_unlock(&g_vkp_qmu);
    observe_upto(v); return r;
}
// The device's one queue idle (vkDeviceWaitIdle would need every queue's lock, the replay's too)
VKPB(vkDeviceWaitIdle, OWN, VkResult, VkDevice d) {
    (void)d; pthread_mutex_lock(&g_vkp_qmu); VkResult r = VP.vkQueueWaitIdle(g_vk.queue); uint64_t v = g_last; pthread_mutex_unlock(&g_vkp_qmu);
    observe_upto(v); return r;
}

// ---------- fences, semaphores, events, queries: the driver's, read through vkp_observe ----------
// A fence the guest sees signaled: the submission it was given to completed (its timeline value)
VKPB(vkCreateFence, PASS, VkResult, VkDevice d, const VkFenceCreateInfo *ci, const VkAllocationCallbacks *a, VkFence *out) { (void)d; (void)a; return VP.vkCreateFence(g_vk.dev, ci, NULL, out); }
VKPB(vkDestroyFence, PASS, void, VkDevice d, VkFence f, const VkAllocationCallbacks *a) { (void)d; (void)a; if (f) fence_forget(f); VP.vkDestroyFence(g_vk.dev, f, NULL); }
VKPB(vkResetFences, PASS, VkResult, VkDevice d, uint32_t n, const VkFence *f) { (void)d; return VP.vkResetFences(g_vk.dev, n, f); }
VKPB(vkGetFenceStatus, PASS, VkResult, VkDevice d, VkFence f) { (void)d; VkResult r = VP.vkGetFenceStatus(g_vk.dev, f); if (r == VK_SUCCESS) observe_upto(fence_value(f)); return r; }
VKPB(vkWaitForFences, PASS, VkResult, VkDevice d, uint32_t n, const VkFence *f, VkBool32 all, uint64_t timeout) {
    (void)d; VkResult r = VP.vkWaitForFences(g_vk.dev, n, f, all, timeout);
    if (r != VK_SUCCESS || !vkp_mem_copying()) return r;
    uint64_t upto = 0;   // waitAll: every fence's submission; else those signaled now
    for (uint32_t i = 0; i < n; i++) if (all || VP.vkGetFenceStatus(g_vk.dev, f[i]) == VK_SUCCESS) { uint64_t v = fence_value(f[i]); if (v > upto) upto = v; }
    observe_upto(upto);
    return r;
}
VKPB(vkCreateSemaphore, PASS, VkResult, VkDevice d, const VkSemaphoreCreateInfo *ci, const VkAllocationCallbacks *a, VkSemaphore *out) { (void)d; (void)a; return VP.vkCreateSemaphore(g_vk.dev, ci, NULL, out); }
VKPB(vkDestroySemaphore, PASS, void, VkDevice d, VkSemaphore s, const VkAllocationCallbacks *a) { (void)d; (void)a; VP.vkDestroySemaphore(g_vk.dev, s, NULL); }
VKPB(vkCreateEvent, PASS, VkResult, VkDevice d, const VkEventCreateInfo *ci, const VkAllocationCallbacks *a, VkEvent *out) { (void)d; (void)a; return VP.vkCreateEvent(g_vk.dev, ci, NULL, out); }
VKPB(vkDestroyEvent, PASS, void, VkDevice d, VkEvent e, const VkAllocationCallbacks *a) { (void)d; (void)a; VP.vkDestroyEvent(g_vk.dev, e, NULL); }
VKPB(vkGetEventStatus, PASS, VkResult, VkDevice d, VkEvent e) { (void)d; VkResult r = VP.vkGetEventStatus(g_vk.dev, e); if (r == VK_EVENT_SET) vkp_observe(); return r; }
VKPB(vkSetEvent, PASS, VkResult, VkDevice d, VkEvent e) { (void)d; return VP.vkSetEvent(g_vk.dev, e); }
VKPB(vkResetEvent, PASS, VkResult, VkDevice d, VkEvent e) { (void)d; return VP.vkResetEvent(g_vk.dev, e); }
VKPB(vkCreateQueryPool, PASS, VkResult, VkDevice d, const VkQueryPoolCreateInfo *ci, const VkAllocationCallbacks *a, VkQueryPool *out) { (void)d; (void)a; return VP.vkCreateQueryPool(g_vk.dev, ci, NULL, out); }
VKPB(vkDestroyQueryPool, PASS, void, VkDevice d, VkQueryPool p, const VkAllocationCallbacks *a) { (void)d; (void)a; VP.vkDestroyQueryPool(g_vk.dev, p, NULL); }
VKPB(vkGetQueryPoolResults, PASS, VkResult, VkDevice d, VkQueryPool p, uint32_t first, uint32_t n, size_t size, void *data, VkDeviceSize stride, VkQueryResultFlags fl) {
    (void)d; VkResult r = VP.vkGetQueryPoolResults(g_vk.dev, p, first, n, size, data, stride, fl); if (r == VK_SUCCESS) vkp_observe(); return r;
}
