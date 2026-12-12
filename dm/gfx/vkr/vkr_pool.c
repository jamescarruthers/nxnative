// Memory pools on Vulkan. NVN gives a pool the game's own memory and hands out GPU addresses that are its CPU addresses (as on Metal, nvn_mtl.h): every pool gets one VkBuffer over its
// range, and an address resolves to (that buffer, offset). How the buffer is backed is behind one small interface (vkr_backing), chosen per pool at creation by DM_VK_POOL:
//   import  VK_EXT_external_memory_host: the buffer's memory is the guest pages themselves (zero-copy, both directions coherent as on Metal's shared buffers). The range is
//           widened to minImportedHostPointerAlignment; a pool the driver refuses falls back to copy (one line per pool)
//   copy    device memory of the pool's size: the whole pool is copied in from guest memory when a submission is committed (after every earlier submission completed, so no
//           GPU work reads or writes it meanwhile), and the guest ranges the submission's commands wrote (copies, uniform updates, buffer clears, texture-to-buffer copies) are
//           copied back when it completes, before its fence is published. A GPU write the replay does not record (none of the ops it replays now) would be lost: such ops say so
//   auto    import when the device has the extension, else copy (the default)
// Which one a phone should use is open until a phone test: a guest page in the import's memory must stay mapped while the GPU may read it (hle_nvn.c keeps a pool's storage
// until Finalize, dm_device_share), and an Android device may lack the extension or refuse anonymous memory; AHardwareBuffer is a third candidate, not written.
#include "vkr.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static pthread_rwlock_t g_pool_lk = PTHREAD_RWLOCK_INITIALIZER;
static vkr_pool **g_pools; static size_t g_npool, g_cpool;   // sorted by base
static uint64_t g_gen;
static const char *g_mode_override;

const char *vkr_pool_mode(void) {
    const char *m = g_mode_override ? g_mode_override : getenv("DM_VK_POOL");
    return m && *m ? m : "auto";
}
void vkr_pool_set_mode(const char *mode) { g_mode_override = mode; }

// ---------- import: VK_EXT_external_memory_host ----------
static int import_create(vkr_pool *p) {
    if (!g_vk.emh || !g_vk.import_align) return 0;
    uint64_t al = g_vk.import_align, lo = (uintptr_t)p->base & ~(al - 1), hi = ((uintptr_t)p->base + p->size + al - 1) & ~(al - 1);
    VkMemoryHostPointerPropertiesEXT hp = {VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (vkGetMemoryHostPointerPropertiesEXT(g_vk.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, (void *)(uintptr_t)lo, &hp)) return 0;
    VkExternalMemoryBufferCreateInfo eb = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, NULL, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    VkBufferCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &eb, 0, hi - lo, VKR_BUF_ALL, VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    if (vkCreateBuffer(g_vk.dev, &ci, NULL, &p->buf)) return 0;
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(g_vk.dev, p->buf, &mr);
    // coherent memory only: the guest writes and the GPU reads with no flush between them, as NVN's CPU-cached pools on the console are coherent with the GPU
    uint32_t t = vkr_mem_type(mr.memoryTypeBits & hp.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkImportMemoryHostPointerInfoEXT imp = {VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, NULL, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, (void *)(uintptr_t)lo};
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imp, hi - lo, t};
    if (t == UINT32_MAX || vkAllocateMemory(g_vk.dev, &ai, NULL, &p->mem)) { vkDestroyBuffer(g_vk.dev, p->buf, NULL); p->buf = VK_NULL_HANDLE; return 0; }
    vkBindBufferMemory(g_vk.dev, p->buf, p->mem, 0);
    p->map = (void *)(uintptr_t)lo;   // the buffer's byte 0
    return 1;
}
static void plain_destroy(vkr_pool *p) { vkr_defer_destroy_buffer(p->buf, p->mem); p->buf = VK_NULL_HANDLE; p->mem = VK_NULL_HANDLE; }
static void import_before(vkr_pool *p) { (void)p; }
static void import_after(vkr_pool *p, uint64_t off, uint64_t n) { (void)p; (void)off; (void)n; }
static const vkr_backing k_import = {"import", import_create, plain_destroy, import_before, import_after};

// ---------- copy: the pool's own device memory ----------
static int copy_create(vkr_pool *p) {
    vkr_buffer b;
    if (!vkr_buffer_make(&b, p->size, VKR_BUF_ALL, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) &&
        !vkr_buffer_make(&b, p->size, VKR_BUF_ALL, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) return 0;
    p->buf = b.buf; p->mem = b.mem; p->map = b.map;
    memcpy(p->map, p->base, p->size);
    return 1;
}
static void copy_destroy(vkr_pool *p) {
    if (p->map) vkUnmapMemory(g_vk.dev, p->mem);
    p->map = NULL; plain_destroy(p);
}
static void copy_before(vkr_pool *p) { memcpy(p->map, p->base, p->size); }
static void copy_after(vkr_pool *p, uint64_t off, uint64_t n) { if (off < p->size) memcpy(p->base + off, (uint8_t *)p->map + off, n > p->size - off ? p->size - off : n); }
static const vkr_backing k_copy = {"copy", copy_create, copy_destroy, copy_before, copy_after};

// the offset of the pool's first byte in its buffer
static inline uint64_t pool_bias(const vkr_pool *p) { return p->back == &k_import ? (uint64_t)((uintptr_t)p->base - (uintptr_t)p->map) : 0; }

static size_t pool_lower(uintptr_t a) {   // first pool whose base is above a
    size_t lo = 0, hi = g_npool;
    while (lo < hi) { size_t m = (lo + hi) / 2; if ((uintptr_t)g_pools[m]->base <= a) lo = m + 1; else hi = m; }
    return lo;
}
static vkr_pool *pool_at_locked(uint64_t addr) {
    size_t i = pool_lower((uintptr_t)addr);
    if (!i) return NULL;
    vkr_pool *p = g_pools[i - 1];
    return addr < (uintptr_t)p->base + p->size ? p : NULL;
}

static void pool_add(const void *mem, uint64_t size, uint32_t flags) {
    if (!mem || !size || !vkr_init()) return;
    vkr_pool *p = calloc(1, sizeof *p);
    p->base = (uint8_t *)mem; p->size = size; p->flags = flags;
    const char *m = vkr_pool_mode();
    if (strcmp(m, "import") && strcmp(m, "copy") && strcmp(m, "auto")) { VKR_RED_ONCE("DM_VK_POOL=%s is not a backing (import, copy, auto): auto", m); m = "auto"; }
    int want_import = !strcmp(m, "import") || (!strcmp(m, "auto") && g_vk.emh);
    if (want_import && import_create(p)) p->back = &k_import;
    else {
        if (want_import) VKR_LOG("[vk] pool %p size %#llx: the driver refused its pages as host memory (%s); it is copied instead", mem, (unsigned long long)size, g_vk.emh ? "import failed" : "no VK_EXT_external_memory_host");
        if (copy_create(p)) p->back = &k_copy;
        else { VKR_LOG("[RED] [vk] pool %p size %#llx: no memory for it, its addresses resolve to nothing", mem, (unsigned long long)size); free(p); return; }
    }
    pthread_rwlock_wrlock(&g_pool_lk);
    p->gen = ++g_gen;
    size_t i = pool_lower((uintptr_t)p->base);
    if (i && pool_at_locked((uintptr_t)p->base)) VKR_RED_ONCE("pool %p overlaps an earlier pool: lookups take the later one", mem);
    if (g_npool == g_cpool) { g_cpool = g_cpool ? 2 * g_cpool : 64; g_pools = realloc(g_pools, g_cpool * sizeof *g_pools); }
    memmove(g_pools + i + 1, g_pools + i, (g_npool - i) * sizeof *g_pools);
    g_pools[i] = p; g_npool++;
    pthread_rwlock_unlock(&g_pool_lk);
}
static void pool_del(const void *mem) {
    pthread_rwlock_wrlock(&g_pool_lk);
    vkr_pool *p = NULL;
    for (size_t i = 0; i < g_npool; i++) if (g_pools[i]->base == mem) { p = g_pools[i]; memmove(g_pools + i, g_pools + i + 1, (g_npool - i - 1) * sizeof *g_pools); g_npool--; break; }
    pthread_rwlock_unlock(&g_pool_lk);
    if (!p) return;
    p->back->destroy(p);   // its buffer goes once every submission made so far completed (vkr_defer_destroy_buffer); a download still pending for it finds the pool gone
    free(p);
}

void mtl_pool_add(const void *mem, uint64_t size) { pool_add(mem, size, 0); }
void mtl_pool_add_flags(const void *mem, uint64_t size, uint32_t flags) { pool_add(mem, size, flags); }
void mtl_pool_del(const void *mem) { pool_del(mem); }
void mtl_pool_replace(const void *const *del, int ndel, const void *const *add, const uint64_t *size, int nadd) {
    VKR_PARTIAL("mtl_pool_replace", "not atomic for lookups on the replay thread: a sparse pool's runs are swapped one at a time");
    for (int i = 0; i < ndel; i++) pool_del(del[i]);
    for (int i = 0; i < nadd; i++) pool_add(add[i], size[i], 0);
}
// Every pool's buffer reaches all of its range on Vulkan: there is no raw-global-memory table to admit addresses to
void mtl_pool_addressed(const void *mem, uint64_t size) { VKR_NOOP("mtl_pool_addressed", "every pool is addressable through its buffer"); (void)mem; (void)size; }
void mtl_pool_unaddress(const void *mem, uint64_t size) { VKR_NOOP("mtl_pool_unaddress", "as mtl_pool_addressed"); (void)mem; (void)size; }

int vkr_pool_find(uint64_t addr, uint64_t len, vkr_pool **out, uint64_t *off) {
    pthread_rwlock_rdlock(&g_pool_lk);
    vkr_pool *p = pool_at_locked(addr);
    int ok = p && (len == MTL_LEN_UNKNOWN || addr + (len ? len : 1) <= (uintptr_t)p->base + p->size);
    if (ok) { *out = p; *off = addr - (uintptr_t)p->base; }
    pthread_rwlock_unlock(&g_pool_lk);
    return ok;
}
int mtl_addr(uint64_t addr, uint64_t len, void **buf, uint64_t *off) {
    vkr_pool *p; uint64_t o;
    if (!vkr_pool_find(addr, len, &p, &o)) return 0;
    *buf = (void *)(uintptr_t)p->buf; *off = o + pool_bias(p);
    return 1;
}
int mtl_addr_known(uint64_t addr, uint64_t len) { vkr_pool *p; uint64_t o; return vkr_pool_find(addr, len, &p, &o); }
int mtl_pool_span(uint64_t addr, uint64_t *lo, uint64_t *hi) {
    vkr_pool *p; uint64_t o;
    if (!vkr_pool_find(addr, 0, &p, &o)) return 0;
    *lo = (uintptr_t)p->base; *hi = (uintptr_t)p->base + p->size; return 1;
}
void mtl_pool_stats(uint64_t s[POOL_STATS]) {
    memset(s, 0, POOL_STATS * sizeof *s);
    pthread_rwlock_rdlock(&g_pool_lk); s[0] = g_npool; pthread_rwlock_unlock(&g_pool_lk);
}

// ---------- copy backing: in at commit, out at completion ----------
// The GPU writes the open submission records into guest memory (vkr_pool_note_gpu_write), taken by the submission at commit (vkr_pool_take_writes) and replayed at completion
typedef struct { uint64_t addr, n; } vkr_range;
static vkr_range *g_wr; static size_t g_nwr, g_cwr;
void vkr_pool_note_gpu_write(uint64_t addr, uint64_t n) {
    if (!n) return;
    if (g_nwr && g_wr[g_nwr - 1].addr + g_wr[g_nwr - 1].n == addr) { g_wr[g_nwr - 1].n += n; return; }
    if (g_nwr == g_cwr) { g_cwr = g_cwr ? 2 * g_cwr : 64; g_wr = realloc(g_wr, g_cwr * sizeof *g_wr); }
    g_wr[g_nwr++] = (vkr_range){addr, n};
}
void *vkr_pool_take_writes(size_t *n) { void *w = g_wr; *n = g_nwr; g_wr = NULL; g_nwr = g_cwr = 0; return w; }
// at completion (completion thread): the writes reach guest memory through the pools that copy
void vkr_pool_writes_done(void *w, size_t n) {
    vkr_range *r = w;
    pthread_rwlock_rdlock(&g_pool_lk);
    for (size_t i = 0; i < n; i++) {
        uint64_t a = r[i].addr, end = a + r[i].n;
        while (a < end) {   // a range may cross pools
            vkr_pool *p = pool_at_locked(a);
            if (!p) { size_t k = pool_lower((uintptr_t)a); if (k >= g_npool || (uintptr_t)g_pools[k]->base >= end) break; a = (uintptr_t)g_pools[k]->base; continue; }
            uint64_t pend = (uintptr_t)p->base + p->size, e = end < pend ? end : pend;
            p->back->after_complete(p, a - (uintptr_t)p->base, e - a);
            a = e;
        }
    }
    pthread_rwlock_unlock(&g_pool_lk);
    free(w);
}
int vkr_pools_copying(void) {
    pthread_rwlock_rdlock(&g_pool_lk);
    int any = 0; for (size_t i = 0; i < g_npool && !any; i++) any = g_pools[i]->back == &k_copy;
    pthread_rwlock_unlock(&g_pool_lk);
    return any;
}
// at commit, after every earlier submission completed (vkr_submit.c waits when vkr_pools_copying): the GPU sees what the CPU wrote
void vkr_pools_before_submit(void) {
    pthread_rwlock_rdlock(&g_pool_lk);
    for (size_t i = 0; i < g_npool; i++) g_pools[i]->back->before_submit(g_pools[i]);
    pthread_rwlock_unlock(&g_pool_lk);
}
const char *vkr_pool_backing_of(uint64_t addr) { vkr_pool *p; uint64_t o; return vkr_pool_find(addr, 0, &p, &o) ? p->back->name : NULL; }

// ---------- virtual (sparse) pools: not replayed yet ----------
void mtl_vbuf_add(const void *buf_obj, const void *pool, const void *mem, uint64_t size) { VKR_TODO("mtl_vbuf_add (buffers in virtual memory pools)"); (void)buf_obj; (void)pool; (void)mem; (void)size; }
void mtl_vbuf_del(const void *buf_obj) { (void)buf_obj; VKR_TODO("mtl_vbuf_del"); }
void mtl_vbuf_drop_pool(const void *pool) { (void)pool; VKR_TODO("mtl_vbuf_drop_pool"); }
void mtl_vbuf_drop_range(const void *mem, uint64_t size) { (void)mem; (void)size; VKR_TODO("mtl_vbuf_drop_range"); }
void mtl_vtex_drop_pool(const void *pool) { (void)pool; VKR_TODO("mtl_vtex_drop_pool"); }
void mtl_vtouch_add(const void *mem, uint64_t size) { (void)mem; (void)size; VKR_TODO("mtl_vtouch_add"); }
void mtl_sparse_alias_delta(int delta) { (void)delta; VKR_TODO("mtl_sparse_alias_delta"); }
void mtl_sp_phys_gone(const void *mem, uint64_t size) { (void)mem; (void)size; VKR_NOOP("mtl_sp_phys_gone", "no sparse placement tiles: nothing shares a physical pool's memory"); }
void mtl_alias_drop_pool(const void *pool) { (void)pool; VKR_NOOP("mtl_alias_drop_pool", "no storage-sharing table: textures own their images"); }
