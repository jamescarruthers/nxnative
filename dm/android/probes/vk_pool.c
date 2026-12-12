// vk_pool: can Vulkan on this device use guest memory in place, as the Metal backend does with
// newBufferWithBytesNoCopy (dm/gfx/nvn/nvn_mtl.h mtl_pool_add: a memory pool is a zero-copy buffer
// whose GPU address equals the CPU address)?
//
// Path A, VK_EXT_external_memory_host: import page-aligned host memory (anonymous mmap of 64 KiB,
//   16 MiB and 256 MiB; a memfd mapping and its second alias; a sub-range of a larger mapping) and
//   bind a VkBuffer (vertex | index | uniform | storage | transfer).
// Path B, AHardwareBuffer: a BLOB buffer with GPU_DATA_BUFFER usage, locked for a CPU pointer and
//   imported with VK_ANDROID_external_memory_android_hardware_buffer; plus its dma-buf fd, taken with
//   AHardwareBuffer_sendHandleToUnixSocket, mapped again at an address of our choosing.
// Each import is proven both ways: CPU writes -> GPU copy out of the buffer sees them; GPU copy into
// the buffer -> the CPU pointer (and any alias) sees it.
//
// Usage: vk_pool [--device=N] [--mprotect]
//   --mprotect  also make an imported page read-only, then let the GPU write it (dirty tracking in the
//               host does this). It can fault the GPU or lose the device, so it is off by default.
// Output: "name<TAB>value[<TAB>note]" lines and the verdicts
//   pool_host_pointer<TAB>yes|no<TAB>reason   and   pool_ahb<TAB>yes|no<TAB>reason
// Exit 1 when Vulkan itself cannot be set up.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>
#define VK_USE_PLATFORM_ANDROID_KHR 1
#include <android/hardware_buffer.h>
#include <vulkan/vulkan.h>

#define KiB (UINT64_C(1) << 10)
#define MiB (UINT64_C(1) << 20)
#define WIN (64 * KiB)   // each proof copies three windows: start, middle, end

static VkInstance g_inst;
static VkPhysicalDevice g_pd;
static VkDevice g_dev;
static VkQueue g_q;
static uint32_t g_qf;
static VkCommandPool g_cp;
static VkPhysicalDeviceMemoryProperties g_mp;
static VkDeviceSize g_align = 4096;   // minImportedHostPointerAlignment
static int g_has_host, g_has_ahb, g_do_mprotect;
static PFN_vkGetMemoryHostPointerPropertiesEXT p_hostprops;
static PFN_vkGetAndroidHardwareBufferPropertiesANDROID p_ahbprops;

// A plain host-visible staging buffer for the copies.
typedef struct { VkBuffer b; VkDeviceMemory m; uint8_t *p; VkDeviceSize size; int coherent; } stage_t;

static const VkBufferUsageFlags POOL_USAGE = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
    VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
    VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;

static int has(VkExtensionProperties *e, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; i++) if (!strcmp(e[i].extensionName, name)) return 1;
    return 0;
}

static void mem_flags(char *out, size_t n, VkMemoryPropertyFlags t) {
    snprintf(out, n, "%s%s%s%s", t & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ? "device_local " : "",
             t & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT ? "host_visible " : "",
             t & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT ? "host_coherent " : "",
             t & VK_MEMORY_PROPERTY_HOST_CACHED_BIT ? "host_cached" : "");
}

// The memory type among `bits` with the most of `want` (coherent first).
static int pick_type(uint32_t bits, VkMemoryPropertyFlags want) {
    int best = -1, score = -1;
    for (uint32_t i = 0; i < g_mp.memoryTypeCount; i++) {
        if (!(bits & (1u << i))) continue;
        VkMemoryPropertyFlags f = g_mp.memoryTypes[i].propertyFlags;
        int s = __builtin_popcount(f & want) * 2 + !!(f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (s > score) { score = s; best = (int)i; }
    }
    return best;
}

static int stage_make(stage_t *s, VkDeviceSize size) {
    memset(s, 0, sizeof *s);
    VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                              .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT };
    if (vkCreateBuffer(g_dev, &bi, NULL, &s->b)) return 0;
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(g_dev, s->b, &mr);
    int t = pick_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (t < 0 || !(g_mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) return 0;
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = (uint32_t)t };
    if (vkAllocateMemory(g_dev, &ai, NULL, &s->m)) return 0;
    if (vkBindBufferMemory(g_dev, s->b, s->m, 0)) return 0;
    if (vkMapMemory(g_dev, s->m, 0, VK_WHOLE_SIZE, 0, (void **)&s->p)) return 0;
    s->size = size;
    s->coherent = !!(g_mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    return 1;
}
static void stage_free(stage_t *s) {
    if (s->m) vkFreeMemory(g_dev, s->m, NULL);
    if (s->b) vkDestroyBuffer(g_dev, s->b, NULL);
    memset(s, 0, sizeof *s);
}
static void stage_flush(stage_t *s) {
    if (s->coherent) return;
    VkMappedMemoryRange r = { .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = s->m, .size = VK_WHOLE_SIZE };
    vkFlushMappedMemoryRanges(g_dev, 1, &r);
}
static void stage_invalidate(stage_t *s) {
    if (s->coherent) return;
    VkMappedMemoryRange r = { .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = s->m, .size = VK_WHOLE_SIZE };
    vkInvalidateMappedMemoryRanges(g_dev, 1, &r);
}

// Copy `n` regions and wait. Barriers: host writes -> transfer, transfer -> host reads.
static VkResult copy_wait(VkBuffer src, VkBuffer dst, const VkBufferCopy *reg, uint32_t n) {
    VkCommandBufferAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = g_cp,
                                       .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    VkCommandBuffer cb; VkResult r = vkAllocateCommandBuffers(g_dev, &ai, &cb);
    if (r) return r;
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    vkBeginCommandBuffer(cb, &bi);
    VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_HOST_WRITE_BIT,
                           .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT };
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    vkCmdCopyBuffer(cb, src, dst, n, reg);
    VkMemoryBarrier mb2 = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                            .dstAccessMask = VK_ACCESS_HOST_READ_BIT };
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb2, 0, NULL, 0, NULL);
    vkEndCommandBuffer(cb);
    VkFenceCreateInfo fi = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence fence; vkCreateFence(g_dev, &fi, NULL, &fence);
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb };
    r = vkQueueSubmit(g_q, 1, &si, fence);
    if (!r) r = vkWaitForFences(g_dev, 1, &fence, VK_TRUE, UINT64_C(5000000000));
    vkDestroyFence(g_dev, fence, NULL);
    vkFreeCommandBuffers(g_dev, g_cp, 1, &cb);
    return r;
}

static uint64_t pat(uint64_t off, uint64_t seed) { return (off * UINT64_C(0x9E3779B97F4A7C15)) ^ seed; }

// Two-direction proof on buffer `buf` whose bytes the CPU sees at `cpu` (and, if given, at `alias`).
// Returns 1 when both directions hold; `why` gets the first mismatch.
static int prove(VkBuffer buf, uint8_t *cpu, uint8_t *alias, VkDeviceSize size, char *why, size_t nwhy) {
    VkDeviceSize win = size < WIN ? size : WIN;
    VkDeviceSize offs[3] = { 0, (size / 2) & ~(VkDeviceSize)255, size - win };
    uint32_t n = size <= win ? 1 : 3;
    stage_t st;
    if (!stage_make(&st, win * n)) { snprintf(why, nwhy, "no staging buffer"); return 0; }
    VkBufferCopy reg[3];
    // 1: CPU -> GPU
    for (uint32_t w = 0; w < n; w++) {
        for (VkDeviceSize i = 0; i < win; i += 8) { uint64_t v = pat(offs[w] + i, 0x1111); memcpy(cpu + offs[w] + i, &v, 8); }
        reg[w] = (VkBufferCopy){ offs[w], w * win, win };
    }
    memset(st.p, 0, win * n); stage_flush(&st);
    VkResult r = copy_wait(buf, st.b, reg, n);
    if (r) { snprintf(why, nwhy, "copy out failed: VkResult %d", r); stage_free(&st); return 0; }
    stage_invalidate(&st);
    for (uint32_t w = 0; w < n; w++)
        for (VkDeviceSize i = 0; i < win; i += 8) {
            uint64_t v; memcpy(&v, st.p + w * win + i, 8);
            if (v != pat(offs[w] + i, 0x1111)) { snprintf(why, nwhy, "GPU did not see the CPU write at +%#llx", (unsigned long long)(offs[w] + i)); stage_free(&st); return 0; }
        }
    // 2: GPU -> CPU
    for (uint32_t w = 0; w < n; w++) {
        for (VkDeviceSize i = 0; i < win; i += 8) { uint64_t v = pat(offs[w] + i, 0x2222); memcpy(st.p + w * win + i, &v, 8); }
        reg[w] = (VkBufferCopy){ w * win, offs[w], win };
    }
    stage_flush(&st);
    r = copy_wait(st.b, buf, reg, n);
    if (r) { snprintf(why, nwhy, "copy in failed: VkResult %d", r); stage_free(&st); return 0; }
    for (uint32_t w = 0; w < n; w++)
        for (VkDeviceSize i = 0; i < win; i += 8) {
            uint64_t v, a; memcpy(&v, cpu + offs[w] + i, 8);
            if (v != pat(offs[w] + i, 0x2222)) { snprintf(why, nwhy, "CPU pointer did not see the GPU write at +%#llx", (unsigned long long)(offs[w] + i)); stage_free(&st); return 0; }
            if (alias) { memcpy(&a, alias + offs[w] + i, 8); if (a != v) { snprintf(why, nwhy, "alias mapping differs at +%#llx", (unsigned long long)(offs[w] + i)); stage_free(&st); return 0; } }
        }
    stage_free(&st);
    snprintf(why, nwhy, "both directions");
    return 1;
}

// ---- Path A: VK_EXT_external_memory_host ----
typedef struct { VkBuffer b; VkDeviceMemory m; } imp_t;

static int host_import(void *p, VkDeviceSize size, imp_t *out, char *why, size_t nwhy) {
    memset(out, 0, sizeof *out);
    if ((uintptr_t)p % g_align || size % g_align) {
        snprintf(why, nwhy, "pointer %p / size %#llx not a multiple of minImportedHostPointerAlignment %#llx", p, (unsigned long long)size, (unsigned long long)g_align);
        return 0;
    }
    VkMemoryHostPointerPropertiesEXT hp = { .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT };
    VkResult r = p_hostprops(g_dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, p, &hp);
    if (r || !hp.memoryTypeBits) { snprintf(why, nwhy, "vkGetMemoryHostPointerPropertiesEXT: VkResult %d, memoryTypeBits %#x", r, hp.memoryTypeBits); return 0; }
    VkExternalMemoryBufferCreateInfo eb = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                            .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT };
    VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &eb, .size = size, .usage = POOL_USAGE };
    r = vkCreateBuffer(g_dev, &bi, NULL, &out->b);
    if (r) { snprintf(why, nwhy, "vkCreateBuffer: VkResult %d", r); return 0; }
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(g_dev, out->b, &mr);
    uint32_t bits = mr.memoryTypeBits & hp.memoryTypeBits;
    if (!bits || mr.size > size) {
        snprintf(why, nwhy, "buffer needs types %#x size %#llx; host pointer gives types %#x size %#llx", mr.memoryTypeBits,
                 (unsigned long long)mr.size, hp.memoryTypeBits, (unsigned long long)size);
        vkDestroyBuffer(g_dev, out->b, NULL); out->b = 0; return 0;
    }
    int t = pick_type(bits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkImportMemoryHostPointerInfoEXT ii = { .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                                            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, .pHostPointer = p };
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &ii, .allocationSize = size, .memoryTypeIndex = (uint32_t)t };
    r = vkAllocateMemory(g_dev, &ai, NULL, &out->m);
    if (r) { snprintf(why, nwhy, "vkAllocateMemory(import): VkResult %d", r); vkDestroyBuffer(g_dev, out->b, NULL); out->b = 0; return 0; }
    r = vkBindBufferMemory(g_dev, out->b, out->m, 0);
    if (r) { snprintf(why, nwhy, "vkBindBufferMemory: VkResult %d", r); return 0; }
    char fl[96]; mem_flags(fl, sizeof fl, g_mp.memoryTypes[t].propertyFlags);
    snprintf(why, nwhy, "type %d (%s), types allowed %#x", t, fl, bits);
    return 1;
}
static void imp_free(imp_t *m) {
    if (m->b) vkDestroyBuffer(g_dev, m->b, NULL);
    if (m->m) vkFreeMemory(g_dev, m->m, NULL);
    memset(m, 0, sizeof *m);
}

// Import, prove, release. Returns 1 on success.
static int host_case(const char *name, void *p, uint8_t *alias, VkDeviceSize size) {
    imp_t m; char why[256], how[256];
    if (!host_import(p, size, &m, why, sizeof why)) { printf("%s\tno\t%s\n", name, why); imp_free(&m); return 0; }
    int ok = prove(m.b, p, alias, size, how, sizeof how);
    printf("%s\t%s\t%s; %s\n", name, ok ? "yes" : "no", how, why);
    imp_free(&m);
    return ok;
}

static int memfd(const char *name) {
#ifdef SYS_memfd_create
    return (int)syscall(SYS_memfd_create, name, 1U);
#else
    (void)name; errno = ENOSYS; return -1;
#endif
}

static void path_host(void) {
    if (!g_has_host) { printf("pool_host_pointer\tno\tVK_EXT_external_memory_host not reported\n"); return; }
    printf("host.minImportedHostPointerAlignment\t%llu\n", (unsigned long long)g_align);
    static const VkDeviceSize sizes[] = { 64 * KiB, 16 * MiB, 256 * MiB };
    int anon_ok = 0, anon_n = 0;
    char fails[512] = "";
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        VkDeviceSize sz = (sizes[i] + g_align - 1) / g_align * g_align;
        void *p = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        char nm[64]; snprintf(nm, sizeof nm, "host_anon_%lluK", (unsigned long long)(sz >> 10));
        anon_n++;
        if (p == MAP_FAILED) { printf("%s\tno\tmmap errno %d\n", nm, errno); continue; }
        if (host_case(nm, p, NULL, sz)) anon_ok++;
        else { size_t l = strlen(fails); snprintf(fails + l, sizeof fails - l, "%s%s", l ? "," : "", nm); }
        munmap(p, sz);
    }
    // memfd: shared mapping, plus a second mapping of the same pages that must see the GPU's writes.
    int fd = memfd("dm-probe-pool");
    VkDeviceSize msz = (16 * MiB + g_align - 1) / g_align * g_align;
    if (fd < 0 || ftruncate(fd, (off_t)msz)) printf("host_memfd\tno\tmemfd/ftruncate errno %d\n", errno);
    else {
        uint8_t *a = mmap(NULL, msz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        uint8_t *b = mmap(NULL, msz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (a == MAP_FAILED || b == MAP_FAILED) printf("host_memfd\tno\tmmap errno %d\n", errno);
        else {
            if (!host_case("host_memfd_shared", a, b, msz)) { size_t l = strlen(fails); snprintf(fails + l, sizeof fails - l, "%smemfd", l ? "," : ""); }
            // Both aliases imported at once (the host keeps several mappings of one page).
            imp_t ma, mb; char w1[256], w2[256];
            int ia = host_import(a, msz, &ma, w1, sizeof w1), ib = host_import(b, msz, &mb, w2, sizeof w2);
            printf("host_memfd_both_aliases_imported\t%s\t%s | %s\n", ia && ib ? "yes" : "no", w1, w2);
            imp_free(&ma); imp_free(&mb);
        }
        if (a != MAP_FAILED) munmap(a, msz);
        if (b != MAP_FAILED) munmap(b, msz);
    }
    if (fd >= 0) close(fd);

    // Sub-ranges of one larger mapping, imported while the whole is imported too.
    VkDeviceSize big = 64 * MiB;
    uint8_t *m = mmap(NULL, big, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) printf("host_subrange\tno\tmmap errno %d\n", errno);
    else {
        imp_t whole; char ww[256];
        int iw = host_import(m, big, &whole, ww, sizeof ww);
        printf("host_subrange_whole_import\t%s\t%s\n", iw ? "yes" : "no", ww);
        size_t pg = (size_t)sysconf(_SC_PAGESIZE);
        VkDeviceSize off_pg = 3 * pg, off_al = 3 * g_align;
        if (off_pg % g_align) printf("host_subrange_page_offset\tno\toffset %#llx is page-aligned but not a multiple of the import alignment %#llx\n", (unsigned long long)off_pg, (unsigned long long)g_align);
        else host_case("host_subrange_page_offset", m + off_pg, NULL, 4 * MiB);
        if (!host_case("host_subrange_align_offset", m + off_al, NULL, 4 * MiB)) { size_t l = strlen(fails); snprintf(fails + l, sizeof fails - l, "%ssubrange", l ? "," : ""); }
        if (iw) {
            char how[256]; int ok = prove(whole.b, m, NULL, big, how, sizeof how);
            printf("host_subrange_whole_after\t%s\t%s\n", ok ? "yes" : "no", how);
        }
        if (g_do_mprotect && iw) {
            // Read-only page under a GPU write: what dirty tracking with mprotect would meet.
            stage_t st;
            if (stage_make(&st, 4096)) {
                memset(st.p, 0x77, 4096); stage_flush(&st);
                if (mprotect(m + 8 * MiB, pg, PROT_READ)) printf("host_mprotect_gpu_write\tno\tmprotect errno %d\n", errno);
                else {
                    VkBufferCopy reg = { 0, 8 * MiB, 4096 };
                    VkResult r = copy_wait(st.b, whole.b, &reg, 1);
                    printf("host_mprotect_gpu_write\t%s\tVkResult %d; page byte now %#x (0x77 = the GPU wrote through the read-only CPU mapping)\n",
                           r ? "error" : "done", r, m[8 * MiB]);
                    mprotect(m + 8 * MiB, pg, PROT_READ | PROT_WRITE);
                }
                stage_free(&st);
            }
        }
        imp_free(&whole);
        munmap(m, big);
    }
    if (anon_ok == anon_n && !fails[0]) printf("pool_host_pointer\tyes\tanonymous, memfd (with alias) and sub-range imports all shared both ways\n");
    else if (anon_ok) printf("pool_host_pointer\tno\tpartial: %d of %d anonymous sizes worked; failed: %s\n", anon_ok, anon_n, fails);
    else printf("pool_host_pointer\tno\tno anonymous import worked; failed: %s\n", fails);
}

// ---- Path B: AHardwareBuffer ----
static int ahb_import(AHardwareBuffer *ahb, VkDeviceSize size, imp_t *out, int dedicated, char *why, size_t nwhy) {
    memset(out, 0, sizeof *out);
    VkAndroidHardwareBufferPropertiesANDROID ap = { .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID };
    VkResult r = p_ahbprops(g_dev, ahb, &ap);
    if (r) { snprintf(why, nwhy, "vkGetAndroidHardwareBufferPropertiesANDROID: VkResult %d", r); return 0; }
    VkExternalMemoryBufferCreateInfo eb = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                            .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID };
    VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &eb, .size = size, .usage = POOL_USAGE };
    r = vkCreateBuffer(g_dev, &bi, NULL, &out->b);
    if (r) { snprintf(why, nwhy, "vkCreateBuffer: VkResult %d", r); return 0; }
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(g_dev, out->b, &mr);
    uint32_t bits = mr.memoryTypeBits & ap.memoryTypeBits;
    if (!bits || mr.size > ap.allocationSize) {
        snprintf(why, nwhy, "buffer types %#x size %#llx; AHB types %#x allocationSize %#llx", mr.memoryTypeBits,
                 (unsigned long long)mr.size, ap.memoryTypeBits, (unsigned long long)ap.allocationSize);
        return 0;
    }
    int t = pick_type(bits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryDedicatedAllocateInfo ded = { .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .buffer = out->b };
    VkImportAndroidHardwareBufferInfoANDROID ii = { .sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID,
                                                    .pNext = dedicated ? &ded : NULL, .buffer = ahb };
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &ii, .allocationSize = ap.allocationSize, .memoryTypeIndex = (uint32_t)t };
    r = vkAllocateMemory(g_dev, &ai, NULL, &out->m);
    if (r) { snprintf(why, nwhy, "vkAllocateMemory(AHB%s): VkResult %d", dedicated ? ", dedicated" : "", r); return 0; }
    r = vkBindBufferMemory(g_dev, out->b, out->m, 0);
    if (r) { snprintf(why, nwhy, "vkBindBufferMemory: VkResult %d", r); return 0; }
    char fl[96]; mem_flags(fl, sizeof fl, g_mp.memoryTypes[t].propertyFlags);
    snprintf(why, nwhy, "type %d (%s), allocationSize %#llx%s", t, fl, (unsigned long long)ap.allocationSize, dedicated ? ", dedicated" : "");
    return 1;
}

static AHardwareBuffer *ahb_alloc(uint64_t size, int *err) {
    AHardwareBuffer_Desc d = { .width = (uint32_t)size, .height = 1, .layers = 1, .format = AHARDWAREBUFFER_FORMAT_BLOB,
                               .usage = AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER | AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
                                        AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN };
    AHardwareBuffer *b = NULL;
    *err = AHardwareBuffer_allocate(&d, &b);
    return *err ? NULL : b;
}

// The AHB's file descriptors, received through a socket pair; maps the one whose size matches at a
// chosen address and compares it with the locked pointer.
static void ahb_fd_remap(AHardwareBuffer *ahb, uint8_t *cpu, uint64_t size) {
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv)) { printf("ahb_fd_remap\tno\tsocketpair errno %d\n", errno); return; }
    int r = AHardwareBuffer_sendHandleToUnixSocket(ahb, sv[0]);
    if (r) { printf("ahb_fd_remap\tno\tsendHandleToUnixSocket %d\n", r); close(sv[0]); close(sv[1]); return; }
    char data[4096]; char ctl[CMSG_SPACE(sizeof(int) * 16)];
    struct iovec iov = { data, sizeof data };
    struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = ctl, .msg_controllen = sizeof ctl };
    ssize_t n = recvmsg(sv[1], &mh, 0);
    close(sv[0]); close(sv[1]);
    if (n < 0) { printf("ahb_fd_remap\tno\trecvmsg errno %d\n", errno); return; }
    int found = 0;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
        int nfd = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
        int *fds = (int *)CMSG_DATA(c);
        for (int i = 0; i < nfd; i++) {
            off_t end = lseek(fds[i], 0, SEEK_END);
            char link[256] = "", path[64]; snprintf(path, sizeof path, "/proc/self/fd/%d", fds[i]);
            ssize_t ln = readlink(path, link, sizeof link - 1); if (ln > 0) link[ln] = 0;
            printf("ahb_fd.%d\tsize %lld\t%s\n", i, (long long)end, link);
            if (!found && end >= (off_t)size) {
                // Place it inside a reservation, like guest memory at a fixed guest address.
                uint8_t *res = mmap(NULL, size + 2 * MiB, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
                uint8_t *at = res == MAP_FAILED ? NULL : (uint8_t *)(((uintptr_t)res + MiB) & ~(uintptr_t)(MiB - 1));
                uint8_t *m = at ? mmap(at, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fds[i], 0) : MAP_FAILED;
                if (m == MAP_FAILED) printf("ahb_fd_remap\tno\tmmap of fd %d errno %d (%s)\n", i, errno, strerror(errno));
                else {
                    cpu[64] = 0x3c; int same1 = m[64] == 0x3c;
                    m[128] = 0xc3; int same2 = cpu[128] == 0xc3;
                    printf("ahb_fd_remap\t%s\tfd %d mapped at chosen address %p; locked pointer -> remap %s, remap -> locked pointer %s\n",
                           same1 && same2 ? "yes" : "no", i, (void *)m, same1 ? "seen" : "not seen", same2 ? "seen" : "not seen");
                    found = 1;
                }
                if (res != MAP_FAILED) munmap(res, size + 2 * MiB);
            }
            close(fds[i]);
        }
    }
    if (!found) printf("ahb_fd_remap\tno\tno received fd could be mapped at the buffer's size (%zd bytes of handle data)\n", n);
}

static void path_ahb(void) {
    if (!g_has_ahb) { printf("pool_ahb\tno\tVK_ANDROID_external_memory_android_hardware_buffer not reported\n"); return; }
    uint64_t size = 16 * MiB;
    int err;
    AHardwareBuffer *ahb = ahb_alloc(size, &err);
    if (!ahb) { printf("pool_ahb\tno\tAHardwareBuffer_allocate(BLOB, GPU_DATA_BUFFER, 16 MiB) = %d\n", err); return; }
    void *cpu = NULL;
    int lr = AHardwareBuffer_lock(ahb, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, NULL, &cpu);
    if (lr || !cpu) { printf("pool_ahb\tno\tAHardwareBuffer_lock = %d\n", lr); AHardwareBuffer_release(ahb); return; }
    printf("ahb_lock_pointer\t%p\n", cpu);
    imp_t m; char why[256], how[256];
    int ok = ahb_import(ahb, size, &m, 0, why, sizeof why);
    if (!ok) { printf("ahb_import\tno\t%s\n", why); imp_free(&m); ok = ahb_import(ahb, size, &m, 1, why, sizeof why); }
    printf("ahb_import\t%s\t%s\n", ok ? "yes" : "no", why);
    int proved = 0;
    if (ok) {
        // The CPU pointer stays locked while the GPU reads and writes the buffer.
        proved = prove(m.b, cpu, NULL, size, how, sizeof how);
        printf("ahb_locked_during_gpu\t%s\t%s\n", proved ? "yes" : "no", how);
        // vkMapMemory of the imported memory, when its type is host-visible: same bytes?
        void *vp = NULL;
        if (!vkMapMemory(g_dev, m.m, 0, VK_WHOLE_SIZE, 0, &vp) && vp) {
            ((uint8_t *)cpu)[4096] = 0x5a;
            printf("ahb_vkmap\t%p\tsame bytes as the locked pointer: %s; same address: %s\n", vp,
                   ((uint8_t *)vp)[4096] == 0x5a ? "yes" : "no", vp == cpu ? "yes" : "no");
            vkUnmapMemory(g_dev, m.m);
        } else printf("ahb_vkmap\tno\tvkMapMemory failed or the type is not host-visible\n");
    }
    ahb_fd_remap(ahb, cpu, size);
    void *cpu2 = NULL;
    AHardwareBuffer_unlock(ahb, NULL);
    if (!AHardwareBuffer_lock(ahb, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, NULL, &cpu2)) {
        printf("ahb_relock_same_pointer\t%s\t%p\n", cpu2 == cpu ? "yes" : "no", cpu2);
        AHardwareBuffer_unlock(ahb, NULL);
    }
    imp_free(&m);
    AHardwareBuffer_release(ahb);

    // Largest BLOB that allocates and locks.
    static const unsigned mbs[] = { 1, 16, 64, 128, 256, 384, 512, 640, 768, 896, 1024 };
    unsigned largest = 0;
    for (size_t i = 0; i < sizeof mbs / sizeof mbs[0]; i++) {
        AHardwareBuffer *b = ahb_alloc((uint64_t)mbs[i] * MiB, &err);
        if (!b) { printf("ahb_alloc_%uM\tno\t%d\n", mbs[i], err); continue; }
        void *p = NULL;
        int l = AHardwareBuffer_lock(b, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, NULL, &p);
        printf("ahb_alloc_%uM\tyes\tlock %s\n", mbs[i], l || !p ? "failed" : "ok");
        if (!l && p) { largest = mbs[i]; AHardwareBuffer_unlock(b, NULL); }
        AHardwareBuffer_release(b);
    }
    printf("ahb_largest_mib\t%u\n", largest);
    if (proved) printf("pool_ahb\tyes\timported, both directions while locked; largest BLOB %u MiB\n", largest);
    else printf("pool_ahb\tno\t%s\n", ok ? how : why);
}

int main(int argc, char **argv) {
    uint32_t want = 0;
    for (int i = 1; i < argc; i++) {
        if (!strncmp(argv[i], "--device=", 9)) want = (uint32_t)atoi(argv[i] + 9);
        else if (!strcmp(argv[i], "--mprotect")) g_do_mprotect = 1;
        else { fprintf(stderr, "usage: %s [--device=N] [--mprotect]\n", argv[0]); return 2; }
    }
    printf("probe\tvk_pool\n");
    printf("page_size\t%ld\n", sysconf(_SC_PAGESIZE));
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "vk_pool", .apiVersion = VK_API_VERSION_1_1 };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkResult r = vkCreateInstance(&ici, NULL, &g_inst);
    if (r) { printf("error\tvkCreateInstance %d\n", r); return 1; }
    uint32_t nd = 0;
    vkEnumeratePhysicalDevices(g_inst, &nd, NULL);
    if (!nd || want >= nd) { printf("error\tno Vulkan device %u (%u found)\n", want, nd); return 1; }
    VkPhysicalDevice *devs = calloc(nd, sizeof *devs);
    vkEnumeratePhysicalDevices(g_inst, &nd, devs);
    g_pd = devs[want];

    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(g_pd, NULL, &ne, NULL);
    VkExtensionProperties *ext = calloc(ne ? ne : 1, sizeof *ext);
    vkEnumerateDeviceExtensionProperties(g_pd, NULL, &ne, ext);
    g_has_host = has(ext, ne, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
    g_has_ahb = has(ext, ne, VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME);
    int has_qff = has(ext, ne, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME);
    int has_drv = has(ext, ne, VK_KHR_DRIVER_PROPERTIES_EXTENSION_NAME);

    VkPhysicalDeviceProperties props; vkGetPhysicalDeviceProperties(g_pd, &props);
    VkPhysicalDeviceDriverProperties drv = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES };
    VkPhysicalDeviceExternalMemoryHostPropertiesEXT emh = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT };
    VkPhysicalDeviceProperties2 p2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
    void **tail = &p2.pNext;
    int drv_ok = props.apiVersion >= VK_API_VERSION_1_2 || has_drv;
    if (drv_ok) { *tail = &drv; tail = &drv.pNext; }
    if (g_has_host) { *tail = &emh; tail = &emh.pNext; }
    vkGetPhysicalDeviceProperties2(g_pd, &p2);
    printf("device_name\t%s\n", props.deviceName);
    printf("api_version\t%u.%u.%u\n", VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion), VK_API_VERSION_PATCH(props.apiVersion));
    printf("driver_version_raw\t0x%08x\n", props.driverVersion);
    if (drv_ok) {
        printf("driver_id\t%d\n", drv.driverID);
        printf("driver_name\t%s\n", drv.driverName);
        printf("driver_info\t%s\n", drv.driverInfo);
    }
    printf("ext.VK_EXT_external_memory_host\t%d\n", g_has_host);
    printf("ext.VK_ANDROID_external_memory_android_hardware_buffer\t%d\n", g_has_ahb);
    printf("ext.VK_EXT_queue_family_foreign\t%d\n", has_qff);
    if (g_has_host) g_align = emh.minImportedHostPointerAlignment ? emh.minImportedHostPointerAlignment : 4096;
    vkGetPhysicalDeviceMemoryProperties(g_pd, &g_mp);
    for (uint32_t i = 0; i < g_mp.memoryTypeCount; i++) {
        char fl[96]; mem_flags(fl, sizeof fl, g_mp.memoryTypes[i].propertyFlags);
        printf("memory_type.%u\theap %u\t%s\n", i, g_mp.memoryTypes[i].heapIndex, fl);
    }

    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g_pd, &nq, NULL);
    VkQueueFamilyProperties *qf = calloc(nq ? nq : 1, sizeof *qf);
    vkGetPhysicalDeviceQueueFamilyProperties(g_pd, &nq, qf);
    g_qf = UINT32_MAX;
    for (uint32_t i = 0; i < nq; i++) if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { g_qf = i; break; }
    if (g_qf == UINT32_MAX) { printf("error\tno graphics queue\n"); return 1; }

    const char *en[8]; uint32_t nen = 0;
    if (g_has_host) en[nen++] = VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME;
    if (g_has_ahb) {
        en[nen++] = VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME;
        if (has_qff) en[nen++] = VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME;
    }
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = g_qf, .queueCount = 1, .pQueuePriorities = &prio };
    VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci,
                               .enabledExtensionCount = nen, .ppEnabledExtensionNames = en };
    r = vkCreateDevice(g_pd, &dci, NULL, &g_dev);
    if (r) { printf("error\tvkCreateDevice %d\n", r); return 1; }
    vkGetDeviceQueue(g_dev, g_qf, 0, &g_q);
    VkCommandPoolCreateInfo cpi = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = g_qf };
    if (vkCreateCommandPool(g_dev, &cpi, NULL, &g_cp)) { printf("error\tvkCreateCommandPool\n"); return 1; }
    p_hostprops = (PFN_vkGetMemoryHostPointerPropertiesEXT)vkGetDeviceProcAddr(g_dev, "vkGetMemoryHostPointerPropertiesEXT");
    p_ahbprops = (PFN_vkGetAndroidHardwareBufferPropertiesANDROID)vkGetDeviceProcAddr(g_dev, "vkGetAndroidHardwareBufferPropertiesANDROID");
    if (g_has_host && !p_hostprops) g_has_host = 0;
    if (g_has_ahb && !p_ahbprops) g_has_ahb = 0;

    fflush(stdout);
    path_host();
    path_ahb();
    vkDeviceWaitIdle(g_dev);
    vkDestroyCommandPool(g_dev, g_cp, NULL);
    vkDestroyDevice(g_dev, NULL);
    vkDestroyInstance(g_inst, NULL);
    return 0;
}
