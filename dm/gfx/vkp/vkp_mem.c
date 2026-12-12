// Guest memory: the VkDeviceMemory the guest allocates, maps and binds. A Switch maps memory at addresses below 2^39 (docs/reference/memory.md, the guest block on Linux), and a
// guest pointer may be packed into 39 bits, so what the guest maps is pages this layer places there, not the driver's own mapping (on a 48-bit Linux address space the driver
// maps near the top). Those pages back the driver's memory in one of two ways (vkp.h, vkp_backing), chosen per allocation by DM_VK_POOL as vkr_pool.c chooses a pool's:
//   import  VK_EXT_external_memory_host: the pages are the driver's memory (zero-copy). Every guest buffer is made importable (VkExternalMemoryBufferCreateInfo) while this
//           backing is on, since a buffer is made before the memory it is bound to is known. An allocation the driver refuses falls back to copy (one line each)
//   copy    the driver's own host-visible memory beside the pages, copied in before a submission once every earlier one completed, and the bytes the GPU changed merged back
//           when the guest can learn of completed work (vkp_queue.c vkp_observe): a three-way merge against what the copy-in put there, so a CPU write made meanwhile to
//           other bytes stays. Only memory the guest has mapped is copied
//   auto    import when the device has the extension (the default)
// Images: an optimal-tiling image cannot live in a copied range (the copy-in would overwrite it) nor, on most drivers, in imported host memory, so an image bound to
// host-visible guest memory gets device memory of its own; the guest's memory range then holds nothing of it (a linear image under the import backing says so in a red line).
// Device-local memory (the console's type 0, never mapped) is the driver's own allocation ("direct").
#include "vkp.h"
#include <sys/mman.h>
#include <errno.h>

static uint32_t g_ht_direct = UINT32_MAX, g_ht_copy[VKP_GTYPES] = {UINT32_MAX, UINT32_MAX, UINT32_MAX}, g_ht_import = UINT32_MAX;
static int g_import;   // buffers are made importable and host-visible memory is imported
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;   // the copy list, the image table
static vkp_mem *g_copies; static int g_ncopy_mapped;

const char *vkp_mem_mode(void) {
    const char *m = getenv("DM_VK_POOL");
    if (!m || !*m) return "auto";
    if (strcmp(m, "import") && strcmp(m, "copy") && strcmp(m, "auto")) { VKP_RED_ONCE("DM_VK_POOL=%s is not a backing (import, copy, auto): auto", m); return "auto"; }
    return m;
}

// ---------- guest pages below 2^39 ----------
// The driver's or the C library's mapping is used when it is low enough (a 39-bit kernel, the Mac's bottom-up layout); otherwise the lowest free place from 256 GiB up
// (above the guest block, which hle_svc.c reserve_low places from 4 GiB) in steps of the length, below 2^39 (MAP_FIXED_NOREPLACE; an older kernel takes it as a hint)
#define LOW_TOP (UINT64_C(1) << 39)
#define LOW_FROM (UINT64_C(1) << 38)
void *vkp_guest_pages(size_t len) {
    size_t pg = (size_t)sysconf(_SC_PAGESIZE);
    len = (len + pg - 1) & ~(pg - 1);
    if (g_vk.import_align > pg) len = (len + g_vk.import_align - 1) & ~(size_t)(g_vk.import_align - 1);
    size_t al = g_vk.import_align > pg ? (size_t)g_vk.import_align : pg;
    void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p != MAP_FAILED && (uint64_t)(uintptr_t)p + len <= LOW_TOP && !((uintptr_t)p & (al - 1))) return p;
    if (p != MAP_FAILED) munmap(p, len);
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER; static uint64_t cursor = LOW_FROM;
    pthread_mutex_lock(&mu);
    uint64_t step = len < (UINT64_C(1) << 30) ? (UINT64_C(1) << 30) : ((uint64_t)len + (UINT64_C(1) << 30) - 1) & ~((UINT64_C(1) << 30) - 1);
    void *got = NULL;
    for (int wrapped = 0; wrapped < 2 && !got; wrapped++) {
        for (uint64_t at = cursor; at + len <= LOW_TOP && !got; at += step) {
            void *q = mmap((void *)(uintptr_t)at, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
            if (q == MAP_FAILED) continue;
            if ((uint64_t)(uintptr_t)q != at) { munmap(q, len); continue; }   // a kernel without the flag put it elsewhere
            got = q; cursor = at + step;   // the next one in the next step (small ones share a step's address space only when freed and wrapped round)
        }
        if (!got) cursor = LOW_FROM;
    }
    pthread_mutex_unlock(&mu);
    if (got) return got;
    VKP_RED_ONCE("no free place below 2^39 for %zu bytes of mapped memory: mapped above it (a game that packs pointers into 39 bits would cut it)", len);
    p = mmap(NULL, len + al, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return NULL;
    uintptr_t a = ((uintptr_t)p + al - 1) & ~(uintptr_t)(al - 1);
    if (a > (uintptr_t)p) munmap(p, a - (uintptr_t)p);
    if ((uintptr_t)p + len + al > a + len) munmap((void *)(a + len), (uintptr_t)p + len + al - (a + len));
    return (void *)a;
}
void vkp_guest_pages_free(void *p, size_t len) { if (p) munmap(p, len); }
static size_t pages_len(VkDeviceSize n) {
    size_t pg = (size_t)sysconf(_SC_PAGESIZE), al = g_vk.import_align > pg ? (size_t)g_vk.import_align : pg;
    return ((size_t)n + al - 1) & ~(al - 1);
}

// ---------- host memory types ----------
static uint32_t type_in(uint32_t bits, VkMemoryPropertyFlags want) { return vkr_mem_type(bits, want); }
static void types_once(void) {
    const VkMemoryPropertyFlags dl = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, hv = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                cached = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    g_ht_direct = type_in(~0u, dl);
    if (g_ht_direct == UINT32_MAX) g_ht_direct = 0;
    // the copy backing reads its memory back for the merge: cached memory first
    uint32_t c = type_in(~0u, hv | cached);
    if (c == UINT32_MAX) c = type_in(~0u, hv | dl);
    if (c == UINT32_MAX) c = type_in(~0u, hv);
    g_ht_copy[0] = g_ht_direct; g_ht_copy[1] = g_ht_copy[2] = c;
    if (strcmp(vkp_mem_mode(), "copy") && g_vk.emh && g_vk.import_align && vkGetMemoryHostPointerPropertiesEXT) {
        // what a page of host memory can be imported as, and whether a buffer of every use can be bound to it
        VkPhysicalDeviceExternalBufferInfo bi = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO, NULL, 0, VKR_BUF_ALL, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
        VkExternalBufferProperties bp = {VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
        VP.vkGetPhysicalDeviceExternalBufferProperties(g_vk.phys, &bi, &bp);
        void *probe = vkp_guest_pages(1);
        VkMemoryHostPointerPropertiesEXT hp = {VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
        if (probe && (bp.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) &&
            !vkGetMemoryHostPointerPropertiesEXT(g_vk.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, probe, &hp)) {
            g_ht_import = type_in(hp.memoryTypeBits, hv);
            if (g_ht_import == UINT32_MAX) g_ht_import = type_in(hp.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
        }
        vkp_guest_pages_free(probe, pages_len(1));
        g_import = g_ht_import != UINT32_MAX;
        if (!g_import) VKP_LOG("the driver imports no host memory for buffers: host-visible memory is copied");
    }
}
static void types_init(void) { static pthread_once_t once = PTHREAD_ONCE_INIT; pthread_once(&once, types_once); }
int vkp_mem_import_ready(void) { types_init(); return g_import; }
// The guest memory types a resource can be bound to: a type is offered when the host memory it stands for can hold the resource
uint32_t vkp_mem_gbits(uint32_t host_bits, int image, int linear) {
    types_init();
    uint32_t g = 0;
    for (uint32_t t = 0; t < VKP_GTYPES; t++) {
        uint32_t ht = !t || (image && (g_import || !linear)) ? g_ht_direct : g_import ? g_ht_import : g_ht_copy[t];
        if (ht != UINT32_MAX && (host_bits & (1u << ht))) g |= 1u << t;
    }
    return g;
}

// ---------- the backings ----------
static int import_alloc(vkp_mem *m) {
    if (!g_import) return 0;
    m->guest_len = pages_len(m->size);
    m->guest = vkp_guest_pages(m->guest_len);
    if (!m->guest) return 0;
    VkMemoryHostPointerPropertiesEXT hp = {VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    VkImportMemoryHostPointerInfoEXT imp = {VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, NULL, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, m->guest};
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imp, m->guest_len, g_ht_import};
    if (vkGetMemoryHostPointerPropertiesEXT(g_vk.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, m->guest, &hp) || !(hp.memoryTypeBits & (1u << g_ht_import)) ||
        VP.vkAllocateMemory(g_vk.dev, &ai, NULL, &m->h)) {
        vkp_guest_pages_free(m->guest, m->guest_len); m->guest = NULL; return 0;
    }
    m->htype = g_ht_import;
    return 1;
}
static void import_free(vkp_mem *m) { VP.vkFreeMemory(g_vk.dev, m->h, NULL); vkp_guest_pages_free(m->guest, m->guest_len); }
static void nothing(vkp_mem *m) { (void)m; }
static const vkp_backing k_import = {"import", import_alloc, import_free, nothing, nothing};

static int copy_alloc(vkp_mem *m) {
    uint32_t t = g_ht_copy[m->gtype];
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, m->size, t};
    if (t == UINT32_MAX || VP.vkAllocateMemory(g_vk.dev, &ai, NULL, &m->h)) return 0;
    m->guest_len = pages_len(m->size);
    m->guest = vkp_guest_pages(m->guest_len);
    m->snap = calloc(1, (size_t)m->size ? (size_t)m->size : 1);
    if (!m->guest || !m->snap || VP.vkMapMemory(g_vk.dev, m->h, 0, VK_WHOLE_SIZE, 0, &m->dev)) {
        VP.vkFreeMemory(g_vk.dev, m->h, NULL); vkp_guest_pages_free(m->guest, m->guest_len); free(m->snap); m->guest = NULL; m->snap = NULL; return 0;
    }
    m->htype = t;
    pthread_mutex_lock(&g_mu); m->next = g_copies; g_copies = m; pthread_mutex_unlock(&g_mu);
    return 1;
}
static void copy_free(vkp_mem *m) {
    pthread_mutex_lock(&g_mu);
    for (vkp_mem **p = &g_copies; *p; p = &(*p)->next) if (*p == m) { *p = m->next; break; }
    if (m->mapped) g_ncopy_mapped--;
    pthread_mutex_unlock(&g_mu);
    VP.vkUnmapMemory(g_vk.dev, m->h); VP.vkFreeMemory(g_vk.dev, m->h, NULL);
    vkp_guest_pages_free(m->guest, m->guest_len); free(m->snap);
}
// in: what the copy puts into the driver's memory is kept as the snapshot first, so a CPU write racing the copy is either in both or in neither
static void copy_in(vkp_mem *m) {
    if (!m->mapped) return;
    memcpy(m->snap, m->guest, (size_t)m->size); memcpy(m->dev, m->snap, (size_t)m->size);
}
// out: every byte the GPU changed since the copy-in goes to the guest's pages (and the snapshot); the other bytes of the pages are left as the CPU has them
static void copy_out(vkp_mem *m) {
    if (!m->mapped) return;
    const uint8_t *d = m->dev; uint8_t *s = m->snap, *g = m->guest; size_t n = (size_t)m->size, i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t a, b; memcpy(&a, d + i, 8); memcpy(&b, s + i, 8);
        if (a == b) continue;
        for (size_t k = i; k < i + 8; k++) if (d[k] != s[k]) { uint8_t v = d[k]; g[k] = v; s[k] = v; }
    }
    for (; i < n; i++) if (d[i] != s[i]) { uint8_t v = d[i]; g[i] = v; s[i] = v; }
}
static const vkp_backing k_copy = {"copy", copy_alloc, copy_free, copy_in, copy_out};

int vkp_mem_copying(void) { pthread_mutex_lock(&g_mu); int n = g_ncopy_mapped; pthread_mutex_unlock(&g_mu); return n > 0; }
void vkp_mem_sync_in_all(void) { pthread_mutex_lock(&g_mu); for (vkp_mem *m = g_copies; m; m = m->next) m->back->sync_in(m); pthread_mutex_unlock(&g_mu); }
void vkp_mem_sync_out_all(void) { pthread_mutex_lock(&g_mu); for (vkp_mem *m = g_copies; m; m = m->next) m->back->sync_out(m); pthread_mutex_unlock(&g_mu); }
// Tests: the backing of a guest allocation ("direct", "import", "copy")
const char *vkp_test_mem_backing(VkDeviceMemory mem) { vkp_mem *m = (vkp_mem *)(void *)mem; return m && m->back ? m->back->name : "direct"; }

// ---------- allocation and mapping ----------
VKPB(vkAllocateMemory, OWN, VkResult, VkDevice d, const VkMemoryAllocateInfo *ai, const VkAllocationCallbacks *a, VkDeviceMemory *out) {
    (void)d; (void)a; types_init();
    if (ai->memoryTypeIndex >= VKP_GTYPES) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    vkp_mem *m = calloc(1, sizeof *m); m->size = ai->allocationSize; m->gtype = ai->memoryTypeIndex;
    if (!m->gtype) {   // device-local: the driver's own, with the guest's chain (a dedicated allocation names real handles)
        VkMemoryAllocateInfo hi = *ai; hi.memoryTypeIndex = g_ht_direct;
        VkResult r = VP.vkAllocateMemory(g_vk.dev, &hi, NULL, &m->h);
        if (r) { free(m); return r; }
        m->htype = g_ht_direct;
    } else {
        int want_import = g_import;
        if (want_import && k_import.alloc(m)) m->back = &k_import;
        else {
            if (want_import) VKP_LOG("memory of %llu bytes: the driver refused its pages as host memory; it is copied instead", (unsigned long long)m->size);
            if (!k_copy.alloc(m)) { free(m); return VK_ERROR_OUT_OF_DEVICE_MEMORY; }
            m->back = &k_copy;
        }
    }
    VKP_OLOG("AllocateMemory %p: %llu bytes, type %u, %s", (void *)m, (unsigned long long)m->size, m->gtype, m->back ? m->back->name : "direct");
    *out = (VkDeviceMemory)(void *)m; return VK_SUCCESS;
}
VKPB(vkFreeMemory, OWN, void, VkDevice d, VkDeviceMemory mem, const VkAllocationCallbacks *a) {
    (void)d; (void)a; vkp_mem *m = (vkp_mem *)(void *)mem;
    if (!m) return;
    if (m->back) m->back->free(m); else VP.vkFreeMemory(g_vk.dev, m->h, NULL);
    free(m);
}
VKPB(vkMapMemory, OWN, VkResult, VkDevice d, VkDeviceMemory mem, VkDeviceSize off, VkDeviceSize size, VkMemoryMapFlags fl, void **pp) {
    (void)d; (void)size; (void)fl; vkp_mem *m = (vkp_mem *)(void *)mem;
    if (!m->back) { VKP_RED_ONCE("the game maps device-local memory (type 0): refused"); return VK_ERROR_MEMORY_MAP_FAILED; }
    if (m->back == &k_copy) {
        pthread_mutex_lock(&g_mu); int first = !m->mapped; pthread_mutex_unlock(&g_mu);
        if (first) {   // the pages start as what the GPU has left in the memory, once every submission so far completed
            vkp_wait_value(vkp_last_value());
            pthread_mutex_lock(&g_mu);
            if (!m->mapped) { memcpy(m->guest, m->dev, (size_t)m->size); memcpy(m->snap, m->guest, (size_t)m->size); m->mapped = 1; g_ncopy_mapped++; }
            pthread_mutex_unlock(&g_mu);
        }
    } else m->mapped = 1;
    *pp = m->guest + off; return VK_SUCCESS;
}
VKP(vkUnmapMemory, OWN, void, VkDevice d, VkDeviceMemory m) { (void)d; (void)m; }   // the pages stay: a later map returns the same address
// The memory types the guest is told of are coherent: nothing to flush (the copy backing copies all of a mapped allocation at each submission)
VKP(vkFlushMappedMemoryRanges, OWN, VkResult, VkDevice d, uint32_t n, const VkMappedMemoryRange *r) { (void)d; (void)n; (void)r; return VK_SUCCESS; }
VKP(vkInvalidateMappedMemoryRanges, OWN, VkResult, VkDevice d, uint32_t n, const VkMappedMemoryRange *r) { (void)d; (void)n; (void)r; vkp_observe(); return VK_SUCCESS; }

// ---------- buffers ----------
VKPB(vkCreateBuffer, PASS, VkResult, VkDevice d, const VkBufferCreateInfo *ci, const VkAllocationCallbacks *a, VkBuffer *out) {
    (void)d; (void)a;
    if (!vkp_mem_import_ready()) return VP.vkCreateBuffer(g_vk.dev, ci, NULL, out);
    for (const VkBaseInStructure *s = ci->pNext; s; s = s->pNext)
        if (s->sType == VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO) { VKP_RED_ONCE("a game buffer with its own external memory types: not made importable"); return VP.vkCreateBuffer(g_vk.dev, ci, NULL, out); }
    VkExternalMemoryBufferCreateInfo eb = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, ci->pNext, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    VkBufferCreateInfo c = *ci; c.pNext = &eb;
    return VP.vkCreateBuffer(g_vk.dev, &c, NULL, out);
}
VKP(vkDestroyBuffer, PASS, void, VkDevice d, VkBuffer b, const VkAllocationCallbacks *a) { (void)d; (void)a; VP.vkDestroyBuffer(g_vk.dev, b, NULL); }
VKP(vkGetBufferMemoryRequirements, OWN, void, VkDevice d, VkBuffer b, VkMemoryRequirements *r) {
    (void)d; VP.vkGetBufferMemoryRequirements(g_vk.dev, b, r); r->memoryTypeBits = vkp_mem_gbits(r->memoryTypeBits, 0, 0);
}
VKP(vkGetBufferMemoryRequirements2, OWN, void, VkDevice d, const VkBufferMemoryRequirementsInfo2 *i, VkMemoryRequirements2 *r) {
    (void)d; VP.vkGetBufferMemoryRequirements2(g_vk.dev, i, r); r->memoryRequirements.memoryTypeBits = vkp_mem_gbits(r->memoryRequirements.memoryTypeBits, 0, 0);
}
static VkResult bind_buffer(VkBuffer b, vkp_mem *m, VkDeviceSize off) {
    VkMemoryRequirements r; VP.vkGetBufferMemoryRequirements(g_vk.dev, b, &r);
    if (!(r.memoryTypeBits & (1u << m->htype))) { VKP_RED_ONCE("a buffer cannot be bound to the memory its guest type stands for (host type %u)", m->htype); return VK_ERROR_OUT_OF_DEVICE_MEMORY; }
    return VP.vkBindBufferMemory(g_vk.dev, b, m->h, off);
}
VKPB(vkBindBufferMemory, OWN, VkResult, VkDevice d, VkBuffer b, VkDeviceMemory m, VkDeviceSize off) { (void)d; return bind_buffer(b, (vkp_mem *)(void *)m, off); }
VKPB(vkBindBufferMemory2, OWN, VkResult, VkDevice d, uint32_t n, const VkBindBufferMemoryInfo *bi) {
    (void)d;
    for (uint32_t i = 0; i < n; i++) {
        if (bi[i].pNext) VKP_RED_ONCE("vkBindBufferMemory2 with a chain (device groups): the chain is ignored");
        VkResult r = bind_buffer(bi[i].buffer, (vkp_mem *)(void *)bi[i].memory, bi[i].memoryOffset);
        if (r) return r;
    }
    return VK_SUCCESS;
}

// ---------- images: a table of the guest's images (tiling, the memory of their own) ----------
typedef struct img_ent { uint64_t key; int linear; VkDeviceMemory own; struct img_ent *next; } img_ent;
enum { IMG_BUCKETS = 4096 };
static img_ent *g_img[IMG_BUCKETS];
static unsigned img_hash(uint64_t k) { k ^= k >> 33; k *= 0xff51afd7ed558ccdull; k ^= k >> 33; return (unsigned)(k & (IMG_BUCKETS - 1)); }
static img_ent *img_find(uint64_t k) { for (img_ent *e = g_img[img_hash(k)]; e; e = e->next) if (e->key == k) return e; return NULL; }
void vkp_image_note(VkImage img, int linear) {
    img_ent *e = calloc(1, sizeof *e); e->key = (uint64_t)(uintptr_t)img; e->linear = linear;
    pthread_mutex_lock(&g_mu); unsigned h = img_hash(e->key); e->next = g_img[h]; g_img[h] = e; pthread_mutex_unlock(&g_mu);
}
void vkp_image_forget(VkImage img) {
    uint64_t k = (uint64_t)(uintptr_t)img; img_ent *e = NULL;
    pthread_mutex_lock(&g_mu);
    for (img_ent **p = &g_img[img_hash(k)]; *p; p = &(*p)->next) if ((*p)->key == k) { e = *p; *p = e->next; break; }
    pthread_mutex_unlock(&g_mu);
    if (e && e->own) VP.vkFreeMemory(g_vk.dev, e->own, NULL);   // after the image itself (the caller destroyed it)
    free(e);
}
int vkp_image_bind(VkImage img, vkp_mem *m, VkDeviceSize off) {
    pthread_mutex_lock(&g_mu); img_ent *e = img_find((uint64_t)(uintptr_t)img); int linear = e && e->linear; pthread_mutex_unlock(&g_mu);
    if (!m->back || (m->back == &k_copy && linear)) return VP.vkBindImageMemory(g_vk.dev, img, m->h, off);
    if (linear) VKP_RED_ONCE("a linear image in imported memory has memory of its own: what the CPU writes through the guest's mapping does not reach it");
    VkMemoryRequirements r; VP.vkGetImageMemoryRequirements(g_vk.dev, img, &r);
    uint32_t t = r.memoryTypeBits & (1u << g_ht_direct) ? g_ht_direct : type_in(r.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (t == UINT32_MAX) t = type_in(r.memoryTypeBits, 0);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, r.size, t};
    VkDeviceMemory own;
    VkResult res = t == UINT32_MAX ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VP.vkAllocateMemory(g_vk.dev, &ai, NULL, &own);
    if (res) return res;
    if ((res = VP.vkBindImageMemory(g_vk.dev, img, own, 0))) { VP.vkFreeMemory(g_vk.dev, own, NULL); return res; }
    pthread_mutex_lock(&g_mu); e = img_find((uint64_t)(uintptr_t)img); if (e) e->own = own; pthread_mutex_unlock(&g_mu);
    if (!e) { VKP_RED_ONCE("an image the layer did not see made was bound: its own memory is not freed with it"); }
    return VK_SUCCESS;
}
VKP_WHY(vkCreateImage, "a BC image on a device without BC is refused (no decode on upload yet); no format is substituted")
VKPB(vkCreateImage, PARTIAL, VkResult, VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *out) {
    (void)d; (void)a;
    if (ci->format >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && ci->format <= VK_FORMAT_BC7_SRGB_BLOCK && !vkp_host_has_bc()) {
        vkr_log("[RED] [vkp] a BC texture (format %d, %ux%u) on a device without BC: decoding on upload is not written, the image is refused", ci->format, ci->extent.width, ci->extent.height);
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    VkResult r = VP.vkCreateImage(g_vk.dev, ci, NULL, out);
    if (r) { vkr_log("[RED] [vkp] vkCreateImage format %d %ux%ux%u: %d", ci->format, ci->extent.width, ci->extent.height, ci->extent.depth, r); return r; }
    vkp_image_note(*out, ci->tiling == VK_IMAGE_TILING_LINEAR);
    return r;
}
VKP(vkDestroyImage, PASS, void, VkDevice d, VkImage i, const VkAllocationCallbacks *a) { (void)d; (void)a; if (!i) return; VP.vkDestroyImage(g_vk.dev, i, NULL); vkp_image_forget(i); }
static int image_linear(VkImage img) { pthread_mutex_lock(&g_mu); img_ent *e = img_find((uint64_t)(uintptr_t)img); int l = e && e->linear; pthread_mutex_unlock(&g_mu); return l; }
VKP(vkGetImageMemoryRequirements, OWN, void, VkDevice d, VkImage i, VkMemoryRequirements *r) {
    (void)d; VP.vkGetImageMemoryRequirements(g_vk.dev, i, r); r->memoryTypeBits = vkp_mem_gbits(r->memoryTypeBits, 1, image_linear(i));
}
VKP(vkGetImageMemoryRequirements2, OWN, void, VkDevice d, const VkImageMemoryRequirementsInfo2 *i, VkMemoryRequirements2 *r) {
    (void)d; VP.vkGetImageMemoryRequirements2(g_vk.dev, i, r); r->memoryRequirements.memoryTypeBits = vkp_mem_gbits(r->memoryRequirements.memoryTypeBits, 1, image_linear(i->image));
}
VKP(vkGetImageSubresourceLayout, PASS, void, VkDevice d, VkImage i, const VkImageSubresource *s, VkSubresourceLayout *l) { (void)d; VP.vkGetImageSubresourceLayout(g_vk.dev, i, s, l); }
VKPB(vkBindImageMemory, OWN, VkResult, VkDevice d, VkImage i, VkDeviceMemory m, VkDeviceSize off) { (void)d; return vkp_image_bind(i, (vkp_mem *)(void *)m, off); }
VKPB(vkBindImageMemory2, OWN, VkResult, VkDevice d, uint32_t n, const VkBindImageMemoryInfo *bi) {
    (void)d;
    for (uint32_t i = 0; i < n; i++) {
        if (bi[i].pNext) VKP_RED_ONCE("vkBindImageMemory2 with a chain (device groups, swapchain memory, planes): the chain is ignored");
        VkResult r = vkp_image_bind(bi[i].image, (vkp_mem *)(void *)bi[i].memory, bi[i].memoryOffset);
        if (r) return r;
    }
    return VK_SUCCESS;
}
