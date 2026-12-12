// The console's window system: VK_NN_vi_surface and VK_KHR_swapchain as hle_vk.m answers them (one 1280x720 or 1920x1080 surface by the operation mode, 2 to 4 images, FIFO),
// on images of the layer's own. A present copies the guest's image into the Vulkan replay's swapchain on the front end's window (vkr_swap_acquire / vkr_swap_record /
// vkr_swap_present, dm/gfx/vkr/vkr_present.c), in a submission of this layer that waits for the guest's semaphores; without a window the picture is copied to host memory
// (the offscreen screen, vkp_screen), as vkr's offscreen present does.
#include "vkp.h"
#include <alloca.h>

void dm_vi_layer_crop(int c[4]);                 // hle_vi.c: x, y, w, h the game last cropped its layer to (all 0 = none)
void dm_guest_frame_tick(void);                  // dm.h: every present
void dm_gfx_enter(void); void dm_gfx_leave(void);   // hle_nvn.c: the gate dm_gfx_suspend closes
int mtl_fps_target(void);                        // the frame rate the host aims at (vkr_stubs.c on Linux)

typedef struct { uint32_t magic; void *window; } vkp_surface;
enum { SURF_MAGIC = 0x76697366u, SC_MAX = 4 };
typedef struct {
    uint32_t n; VkImage img[SC_MAX]; VkDeviceMemory mem[SC_MAX]; VkFormat fmt; VkExtent2D ext;
    int held[SC_MAX]; uint32_t next;
    pthread_mutex_t mu; pthread_cond_t cv;
} vkp_swapchain;

static VkExtent2D surf_ext(void) { return dm_opmode() ? (VkExtent2D){1920, 1080} : (VkExtent2D){1280, 720}; }

// ---------- the surface ----------
VKP(vkCreateViSurfaceNN, OWN, VkResult, VkInstance i, const VkViSurfaceCreateInfoNN *ci, const VkAllocationCallbacks *a, VkSurfaceKHR *out) {
    (void)i; (void)a;
    vkp_surface *s = calloc(1, sizeof *s);
    if (!s) return VK_ERROR_OUT_OF_HOST_MEMORY;
    s->magic = SURF_MAGIC; s->window = ci->window;
    VKP_OLOG("vkCreateViSurfaceNN: window %p", ci->window);
    *out = (VkSurfaceKHR)(void *)s;
    return VK_SUCCESS;
}
VKP(vkDestroySurfaceKHR, OWN, void, VkInstance i, VkSurfaceKHR s, const VkAllocationCallbacks *a) { (void)i; (void)a; free((void *)s); }
VKP(vkGetPhysicalDeviceSurfaceSupportKHR, OWN, VkResult, VkPhysicalDevice pd, uint32_t fam, VkSurfaceKHR s, VkBool32 *ok) { (void)pd; (void)s; *ok = fam == 0; return VK_SUCCESS; }
VKP(vkGetPhysicalDeviceSurfaceCapabilitiesKHR, OWN, VkResult, VkPhysicalDevice pd, VkSurfaceKHR s, VkSurfaceCapabilitiesKHR *c) {
    (void)pd; (void)s; memset(c, 0, sizeof *c);
    c->minImageCount = 2; c->maxImageCount = SC_MAX; c->currentExtent = surf_ext(); c->minImageExtent = (VkExtent2D){1, 1}; c->maxImageExtent = (VkExtent2D){1920, 1080};
    c->maxImageArrayLayers = 1; c->currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR; c->supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    c->supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR | VK_SURFACE_TRANSFORM_INHERIT_BIT_KHR;   // INHERIT: a game asks for it (hle_vk.m, Super Mario Galaxy)
    c->supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    return VK_SUCCESS;
}
VKP(vkGetPhysicalDeviceSurfaceCapabilities2KHR, OWN, VkResult, VkPhysicalDevice pd, const VkPhysicalDeviceSurfaceInfo2KHR *s, VkSurfaceCapabilities2KHR *c) {
    return h_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, s->surface, &c->surfaceCapabilities);
}
static const VkSurfaceFormatKHR k_formats[] = {
    {VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR}, {VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
    {VK_FORMAT_B8G8R8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR}, {VK_FORMAT_R8G8B8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR}};
enum { N_FORMATS = sizeof k_formats / sizeof *k_formats };
VKP(vkGetPhysicalDeviceSurfaceFormatsKHR, OWN, VkResult, VkPhysicalDevice pd, VkSurfaceKHR s, uint32_t *n, VkSurfaceFormatKHR *f) {
    (void)pd; (void)s;
    if (!f) { *n = N_FORMATS; return VK_SUCCESS; }
    uint32_t m = *n < N_FORMATS ? *n : N_FORMATS; memcpy(f, k_formats, m * sizeof *f); *n = m;
    return m < N_FORMATS ? VK_INCOMPLETE : VK_SUCCESS;
}
VKP(vkGetPhysicalDeviceSurfaceFormats2KHR, OWN, VkResult, VkPhysicalDevice pd, const VkPhysicalDeviceSurfaceInfo2KHR *s, uint32_t *n, VkSurfaceFormat2KHR *f) {
    VkSurfaceFormatKHR tmp[N_FORMATS];
    VkResult r = h_vkGetPhysicalDeviceSurfaceFormatsKHR(pd, s->surface, n, f ? tmp : NULL);
    if (f) for (uint32_t i = 0; i < *n; i++) f[i].surfaceFormat = tmp[i];
    return r;
}
VKP(vkGetPhysicalDeviceSurfacePresentModesKHR, OWN, VkResult, VkPhysicalDevice pd, VkSurfaceKHR s, uint32_t *n, VkPresentModeKHR *m) {
    (void)pd; (void)s;
    if (!m) { *n = 1; return VK_SUCCESS; }
    if (!*n) return VK_INCOMPLETE;
    *n = 1; m[0] = VK_PRESENT_MODE_FIFO_KHR; return VK_SUCCESS;
}

// ---------- the swapchain: images of the layer's own ----------
static uint32_t dl_type(uint32_t bits) {
    for (uint32_t i = 0; i < g_vk.mem.memoryTypeCount; i++)
        if ((bits >> i & 1) && (g_vk.mem.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) return i;
    for (uint32_t i = 0; i < g_vk.mem.memoryTypeCount; i++) if (bits >> i & 1) return i;
    return UINT32_MAX;
}
static void sc_free(vkp_swapchain *sc) {
    for (uint32_t i = 0; i < sc->n; i++) { VP.vkDestroyImage(g_vk.dev, sc->img[i], NULL); VP.vkFreeMemory(g_vk.dev, sc->mem[i], NULL); }
    pthread_cond_destroy(&sc->cv); pthread_mutex_destroy(&sc->mu);
    free(sc);
}
VKPB(vkCreateSwapchainKHR, OWN, VkResult, VkDevice d, const VkSwapchainCreateInfoKHR *ci, const VkAllocationCallbacks *a, VkSwapchainKHR *out) {
    (void)d; (void)a;
    int known = 0; for (int i = 0; i < N_FORMATS; i++) known |= k_formats[i].format == ci->imageFormat;
    if (!known) { vkr_log("[RED] [vkp] swapchain format %d is not one the surface offers", ci->imageFormat); return VK_ERROR_FORMAT_NOT_SUPPORTED; }
    vkp_swapchain *sc = calloc(1, sizeof *sc);
    if (!sc) return VK_ERROR_OUT_OF_HOST_MEMORY;
    sc->n = ci->minImageCount < 2 ? 2 : ci->minImageCount > SC_MAX ? SC_MAX : ci->minImageCount;
    sc->fmt = ci->imageFormat; sc->ext = ci->imageExtent;
    pthread_mutex_init(&sc->mu, NULL); pthread_cond_init(&sc->cv, NULL);
    uint32_t made = 0;
    for (; made < sc->n; made++) {
        // the guest's usage, and a transfer source for the present's copy
        VkImageCreateInfo ii = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, ci->imageFormat, {ci->imageExtent.width, ci->imageExtent.height, 1}, 1,
                                ci->imageArrayLayers ? ci->imageArrayLayers : 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, ci->imageUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
        if (ci->flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR) ii.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        if (VP.vkCreateImage(g_vk.dev, &ii, NULL, &sc->img[made])) break;
        VkMemoryRequirements mr; VP.vkGetImageMemoryRequirements(g_vk.dev, sc->img[made], &mr);
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, dl_type(mr.memoryTypeBits)};
        if (ai.memoryTypeIndex == UINT32_MAX || VP.vkAllocateMemory(g_vk.dev, &ai, NULL, &sc->mem[made])) { VP.vkDestroyImage(g_vk.dev, sc->img[made], NULL); break; }
        VP.vkBindImageMemory(g_vk.dev, sc->img[made], sc->mem[made], 0);
    }
    if (made < sc->n) { vkr_log("[RED] [vkp] swapchain image %u of %ux%u format %d could not be made", made, ci->imageExtent.width, ci->imageExtent.height, ci->imageFormat); sc->n = made; sc_free(sc); return VK_ERROR_OUT_OF_DEVICE_MEMORY; }
    if (ci->presentMode != VK_PRESENT_MODE_FIFO_KHR) VKP_RED_ONCE("swapchain present mode %d: presented as FIFO", ci->presentMode);
    VKP_LOG("swapchain %ux%u format %d, %u images (%u asked for)", ci->imageExtent.width, ci->imageExtent.height, ci->imageFormat, sc->n, ci->minImageCount);
    *out = (VkSwapchainKHR)(void *)sc;
    return VK_SUCCESS;
}
VKPB(vkDestroySwapchainKHR, OWN, void, VkDevice d, VkSwapchainKHR h, const VkAllocationCallbacks *a) {
    (void)d; (void)a;
    vkp_swapchain *sc = (vkp_swapchain *)(void *)h;
    if (!sc) return;
    vkp_wait_value(vkp_last_value());   // every present's copy of its images completed
    sc_free(sc);
}
VKP(vkGetSwapchainImagesKHR, OWN, VkResult, VkDevice d, VkSwapchainKHR h, uint32_t *n, VkImage *out) {
    (void)d; vkp_swapchain *sc = (vkp_swapchain *)(void *)h;
    if (!out) { *n = sc->n; return VK_SUCCESS; }
    uint32_t k = *n < sc->n ? *n : sc->n; memcpy(out, sc->img, k * sizeof *out); *n = k;
    return k < sc->n ? VK_INCOMPLETE : VK_SUCCESS;
}
// An image the guest does not hold, in turn; the guest's semaphore and fence signaled by a submission after the present that copied it (a signal's scope is every command
// submitted before it, so the copy is done when they are)
VKPB(vkAcquireNextImageKHR, OWN, VkResult, VkDevice d, VkSwapchainKHR h, uint64_t timeout, VkSemaphore sem, VkFence fence, uint32_t *idx) {
    (void)d; vkp_swapchain *sc = (vkp_swapchain *)(void *)h;
    struct timespec dl; clock_gettime(CLOCK_REALTIME, &dl);
    uint64_t t = timeout > 3600000000000ull ? 3600000000000ull : timeout;
    dl.tv_sec += (time_t)(t / 1000000000ull); dl.tv_nsec += (long)(t % 1000000000ull);
    if (dl.tv_nsec >= 1000000000L) { dl.tv_sec++; dl.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&sc->mu);
    uint32_t k = UINT32_MAX;
    for (;;) {
        for (uint32_t j = 0; j < sc->n; j++) { uint32_t c = (sc->next + j) % sc->n; if (!sc->held[c]) { k = c; break; } }
        if (k != UINT32_MAX) break;
        if (!timeout) { pthread_mutex_unlock(&sc->mu); return VK_NOT_READY; }
        if (pthread_cond_timedwait(&sc->cv, &sc->mu, &dl)) { pthread_mutex_unlock(&sc->mu); return VK_TIMEOUT; }
    }
    sc->held[k] = 1; sc->next = (k + 1) % sc->n;
    pthread_mutex_unlock(&sc->mu);
    if (sem || fence) {
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 0, NULL, sem ? 1u : 0u, &sem};
        VkResult r;
        pthread_mutex_lock(&g_vkp_qmu); vkp_submit_locked(1, &si, fence, &r); pthread_mutex_unlock(&g_vkp_qmu);
        if (r) return r;
    }
    *idx = k;
    return VK_SUCCESS;
}

// ---------- the offscreen screen ----------
static pthread_mutex_t g_scr_mu = PTHREAD_MUTEX_INITIALIZER;
static uint8_t *g_scr; static uint32_t g_scr_w, g_scr_h; static uint64_t g_scr_count;
typedef struct { vkr_buffer b; uint32_t w, h; int bgra; uint64_t val; int pending; } scr_job;
static scr_job g_job;   // one readback in flight, taken in at the next present or vkp_screen (g_scr_mu)
static void job_take(void) {   // g_scr_mu held
    if (!g_job.pending) return;
    vkp_wait_value(g_job.val);
    size_t n = (size_t)g_job.w * g_job.h * 4;
    uint8_t *p = realloc(g_scr, n);
    if (p) {
        g_scr = p; memcpy(p, g_job.b.map, n);
        if (g_job.bgra) for (size_t i = 0; i < n; i += 4) { uint8_t t = p[i]; p[i] = p[i + 2]; p[i + 2] = t; }
        g_scr_w = g_job.w; g_scr_h = g_job.h; g_scr_count++;
    }
    g_job.pending = 0;
}
static int fmt_bgra(VkFormat f) { return f == VK_FORMAT_B8G8R8A8_UNORM || f == VK_FORMAT_B8G8R8A8_SRGB; }
// A buffer for a w x h RGBA8 readback (g_scr_mu held, the last job taken in)
static int job_buffer(uint32_t w, uint32_t h) {
    VkDeviceSize need = (VkDeviceSize)w * h * 4;
    if (g_job.b.buf && g_job.b.size >= need) return 1;
    if (g_job.b.buf) vkr_buffer_drop(&g_job.b);
    return vkr_buffer_make(&g_job.b, need, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
}
int vkp_screen(uint8_t **rgba, uint32_t *w, uint32_t *h, uint64_t *count) {
    pthread_mutex_lock(&g_scr_mu);
    job_take();
    int ok = g_scr != NULL;
    if (ok && rgba) { size_t n = (size_t)g_scr_w * g_scr_h * 4; *rgba = malloc(n); if (*rgba) memcpy(*rgba, g_scr, n); }
    if (w) *w = g_scr_w;
    if (h) *h = g_scr_h;
    if (count) *count = g_scr_count;
    pthread_mutex_unlock(&g_scr_mu);
    return ok;
}

// ---------- a present ----------
static void img_barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to, VkAccessFlags src, VkAccessFlags dst) {
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, src, dst, from, to, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VP.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}
// The replay's present acquire ring (vkr_present.c S.acq) is reused after its image count + 1 >= 4 acquires; vkr waits for its own fence there and this layer passes it none,
// so the submission that waited on that slot is waited for here: the one of 3 successful acquires ago (submissions complete in order)
static uint64_t g_acq_val[4]; static unsigned g_acq_n;
static void present_window(vkp_swapchain *sc, uint32_t k, const int *crop, uint32_t nwait, const VkSemaphore *wait) {
    vkp_wait_value(g_acq_val[(g_acq_n + 1) % 4]);
    vkr_swap_frame sf;
    if (!vkr_swap_acquire(&sf, sc->fmt, 1.0 / mtl_fps_target())) {   // no image to present to (a minimized window, a failed acquire): the frame is dropped
        VKP_OLOG("present dropped (no swapchain image)");
        if (nwait) {   // the guest's semaphores are still waited on, so they are unsignaled again as the guest expects after a present
            VkPipelineStageFlags *st = alloca(nwait * sizeof *st); for (uint32_t i = 0; i < nwait; i++) st[i] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
            VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, nwait, wait, st, 0, NULL, 0, NULL};
            pthread_mutex_lock(&g_vkp_qmu); vkp_submit_locked(1, &si, VK_NULL_HANDLE, NULL); pthread_mutex_unlock(&g_vkp_qmu);
        }
        return;
    }
    int rb = sf.readback && vkr_present_wants_readback() && (sf.fmt == VK_FORMAT_R8G8B8A8_UNORM || sf.fmt == VK_FORMAT_R8G8B8A8_SRGB || fmt_bgra(sf.fmt));
    pthread_mutex_lock(&g_scr_mu);
    if (rb) { job_take(); rb = job_buffer(sf.w, sf.h); }
    vkr_tex x; memset(&x, 0, sizeof x);   // what vkr_swap_record reads of a texture: its image and size
    x.img = sc->img[k]; x.t.d.width = sc->ext.width; x.t.d.height = sc->ext.height;
    VkCommandBuffer cb = vkp_once_begin();
    img_barrier(cb, sc->img[k], VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    vkr_swap_record(cb, &sf, &x, crop, 0, rb);
    if (rb) {
        VkBufferImageCopy c = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {sf.w, sf.h, 1}};
        VP.vkCmdCopyImageToBuffer(cb, sf.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_job.b.buf, 1, &c);
        vkr_swap_finish_layout(cb, &sf);
    }
    img_barrier(cb, sc->img[k], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT);
    VkSemaphore *w = alloca((nwait + 1) * sizeof *w); VkPipelineStageFlags *st = alloca((nwait + 1) * sizeof *st);
    for (uint32_t i = 0; i < nwait; i++) { w[i] = wait[i]; st[i] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT; }
    w[nwait] = sf.wait; st[nwait] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    uint64_t v = vkp_once_submit(cb, nwait + 1, w, st, 1, &sf.signal);
    if (rb) { g_job.w = sf.w; g_job.h = sf.h; g_job.bgra = fmt_bgra(sf.fmt); g_job.val = v; g_job.pending = 1; }
    pthread_mutex_unlock(&g_scr_mu);
    g_acq_val[g_acq_n++ % 4] = v;
    vkr_swap_present(&sf, 0, &g_vkp_qmu);
}
static void present_offscreen(vkp_swapchain *sc, uint32_t k, const int *crop, uint32_t nwait, const VkSemaphore *wait) {
    int ok = sc->fmt == VK_FORMAT_R8G8B8A8_UNORM || sc->fmt == VK_FORMAT_R8G8B8A8_SRGB || fmt_bgra(sc->fmt);
    if (!ok) VKP_RED_ONCE("an offscreen present of swapchain format %d is not written", sc->fmt);
    int32_t r[4] = {0, 0, (int32_t)sc->ext.width, (int32_t)sc->ext.height};
    if (crop) memcpy(r, crop, sizeof r);
    pthread_mutex_lock(&g_scr_mu);
    job_take();
    if (ok) ok = job_buffer((uint32_t)r[2], (uint32_t)r[3]);
    VkCommandBuffer cb = vkp_once_begin();
    if (ok) {
        img_barrier(cb, sc->img[k], VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        VkBufferImageCopy c = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {r[0], r[1], 0}, {(uint32_t)r[2], (uint32_t)r[3], 1}};
        VP.vkCmdCopyImageToBuffer(cb, sc->img[k], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_job.b.buf, 1, &c);
        img_barrier(cb, sc->img[k], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT);
    }
    VkPipelineStageFlags *st = alloca((nwait + 1) * sizeof *st);
    for (uint32_t i = 0; i < nwait; i++) st[i] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    uint64_t v = vkp_once_submit(cb, nwait, wait, st, 0, NULL);
    if (ok) { g_job.w = (uint32_t)r[2]; g_job.h = (uint32_t)r[3]; g_job.bgra = fmt_bgra(sc->fmt); g_job.val = v; g_job.pending = 1; }
    pthread_mutex_unlock(&g_scr_mu);
}
VKP_WHY(vkQueuePresentKHR, "DM_NVN_SHOT and DM_CTL shot are not served; with several swapchains only the first waits for the semaphores; HDR and present modes other than FIFO are not followed")
VKPB(vkQueuePresentKHR, PARTIAL, VkResult, VkQueue q, const VkPresentInfoKHR *pi) {
    (void)q;
    dm_gfx_enter();
    const char *shot = getenv("DM_NVN_SHOT");
    if (shot && *shot) VKP_RED_ONCE("DM_NVN_SHOT and DM_CTL shot are not served for guest Vulkan yet (vkr's shot queue is its own; VKPASS.md)");
    int crop[4]; dm_vi_layer_crop(crop);   // the vi layer crop (hle_vi.c), as hle_vk.m takes it
    for (uint32_t i = 0; i < pi->swapchainCount; i++) {
        vkp_swapchain *sc = (vkp_swapchain *)(void *)pi->pSwapchains[i];
        uint32_t k = pi->pImageIndices[i];
        VkResult r = VK_SUCCESS;
        if (k >= sc->n) r = VK_ERROR_OUT_OF_DATE_KHR;
        else {
            int fit = crop[2] > 0 && crop[3] > 0 && (uint32_t)(crop[0] + crop[2]) <= sc->ext.width && (uint32_t)(crop[1] + crop[3]) <= sc->ext.height;
            uint32_t nwait = i == 0 ? pi->waitSemaphoreCount : 0;   // the guest's semaphores are waited on by the first swapchain's copy
            if (i) VKP_RED_ONCE("a present of %u swapchains: only the first waits for the game's semaphores", pi->swapchainCount);
            vkr_present_shape_note(sc->ext.width, sc->ext.height, fit ? crop : NULL);
            if (i == 0 && vkr_present_has_surface()) present_window(sc, k, fit ? crop : NULL, nwait, pi->pWaitSemaphores);
            else present_offscreen(sc, k, fit ? crop : NULL, nwait, pi->pWaitSemaphores);
            pthread_mutex_lock(&sc->mu); sc->held[k] = 0; pthread_cond_broadcast(&sc->cv); pthread_mutex_unlock(&sc->mu);
        }
        if (pi->pResults) pi->pResults[i] = r;
    }
    dm_gfx_leave();
    dm_guest_frame_tick();
    return VK_SUCCESS;
}
