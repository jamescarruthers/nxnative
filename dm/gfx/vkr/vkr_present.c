// Presentation to a window: a VkSurfaceKHR the platform makes (the Android front end's ANativeWindow through vkr_front.h; the Linux tests' VK_EXT_headless_surface), its
// swapchain, and the copy of each presented window texture into a swapchain image. mtl_present (vkr_submit.c) calls in here when a surface is set, and keeps its offscreen
// copy into host memory (vkr_screen, DM_NVN_SHOT) otherwise.
// The picture is placed as nvn_mtl.m present_encode places it: the crop rectangle of the texture (nvnWindowSetCrop; zero = all of it), rows reversed for a lower-left window
// origin, scaled (linear filter) into the largest rectangle of the picture's shape (mtl_present_layer / mtl_present_screen, nvn_mtl.m present_shape; 1920x1080 by default)
// that fits the swapchain image, centred, the rest black (present_viewport). The copy is a vkCmdBlitImage, so the swapchain format is taken with the texture's own encoding
// (sRGB or not): the bytes go through unconverted, as Metal's present reads raw bytes.
// Threads: the front end's calls (surface made, lost, resized) come from its UI thread; presents from the queue thread. g_mu is held from a present's acquire to its
// vkQueuePresentKHR, so a lost surface waits for a present in flight, then for every submission to complete, before the swapchain and the surface go.
// Synchronization: one binary semaphore per acquire (a ring one longer than the image count; each slot reused once the submission that waited for it completed) and one per
// swapchain image for the present to wait on (an image is not acquired again before its present has been queued).
#include "vkr.h"
#include "vkr_front.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>

uint64_t now_ns(void);

#ifdef __ANDROID__
// VK_KHR_android_surface, declared here: the repository's Vulkan headers (dm/third_party/vulkan-headers) carry only vulkan_core.h
struct ANativeWindow;
typedef VkFlags vkr_android_surface_flags;
typedef struct { VkStructureType sType; const void *pNext; vkr_android_surface_flags flags; struct ANativeWindow *window; } vkr_android_surface_info;
typedef VkResult (VKAPI_PTR *vkr_pfn_create_android_surface)(VkInstance, const vkr_android_surface_info *, const VkAllocationCallbacks *, VkSurfaceKHR *);
#endif

enum { MAX_IMG = 8 };
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static struct {
    VkSurfaceKHR surface; const char *kind;     // kind: "android", "headless"
    int want_w, want_h, resized;                 // the front end's size; resized: remake the swapchain at the next present
    VkSwapchainKHR sc; VkFormat fmt; VkExtent2D ext; int srgb; VkImageUsageFlags usage;
    uint32_t nimg; VkImage img[MAX_IMG]; VkSemaphore done[MAX_IMG];
    VkSemaphore acq[MAX_IMG + 1]; uint64_t acq_fence[MAX_IMG + 1]; uint32_t acq_at;
    uint64_t presents, made, dropped; uint64_t last_ns;
} S;
static int g_readback;                             // tests: each present also copies the swapchain image to the offscreen screen (vkr_screen)
void vkr_test_present_readback(int on) { g_readback = on != 0; }
int vkr_present_wants_readback(void) { return g_readback; }

// ---------- the picture's place (nvn_mtl.m present_shape, present_viewport, present_crop_rect) ----------
static _Atomic uint64_t g_layer_shape, g_screen_shape;   // w | h << 32, 0 = none
void mtl_present_layer(uint32_t w, uint32_t h) { atomic_store(&g_layer_shape, (uint64_t)w | (uint64_t)h << 32); }
void mtl_present_screen(uint32_t w, uint32_t h) { atomic_store(&g_screen_shape, (uint64_t)w | (uint64_t)h << 32); }
static void present_shape(uint32_t tw, uint32_t th, const int crop[4], double *w, double *h) {
    uint64_t v = atomic_load(&g_screen_shape);
    double sr = v ? (double)(uint32_t)v / (double)(v >> 32) : 0;
    if (v && crop && crop[2] > 0 && crop[3] > 0 && fabs(((double)crop[2] / crop[3]) / sr - 1) < 0.01) { *w = crop[2]; *h = crop[3]; return; }
    if (v && fabs(((double)tw / th) / sr - 1) < 0.01) { *w = tw; *h = th; return; }
    v = atomic_load(&g_layer_shape);
    *w = v ? (double)(uint32_t)v : 1920; *h = v ? (double)(v >> 32) : 1080;
}
// The picture's shape for the front end's layout (front.h front_picture_shape: the Android front end maps touches onto the picture with it), at every present of a texture, as
// nvn_mtl.m present_now: reported when its width / height changes by more than 0.1 %, not on a size change of the same shape
void vkr_present_shape_note(uint32_t tw, uint32_t th, const int crop[4]) {
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER; static double last;
    double w, h; present_shape(tw, th, crop, &w, &h);
    double a = w / h;
    pthread_mutex_lock(&mu);
    int changed = fabs(a - last) > last * 0.001;
    if (changed) last = a;
    pthread_mutex_unlock(&mu);
    if (!changed) return;
    VKR_LOG("[vk] present: picture shape %.0fx%.0f (%.3f:1) for the front end's layout", w, h, a);
    front_picture_shape((int)w, (int)h);
}
// x, y, w, h of the picture on a dw x dh canvas
void vkr_present_viewport(double pw, double ph, double dw, double dh, int32_t vp[4]) {
    double s = fmin(dw / pw, dh / ph), w = round(pw * s), h = round(ph * s);
    vp[0] = (int32_t)floor((dw - w) / 2); vp[1] = (int32_t)floor((dh - h) / 2); vp[2] = (int32_t)w; vp[3] = (int32_t)h;
    if (fabs((dw / dh) / (pw / ph) - 1) < 0.01) { vp[0] = vp[1] = 0; vp[2] = (int32_t)dw; vp[3] = (int32_t)dh; }
}
// The source rectangle: the crop (zero = the whole texture); 0 when it lies outside the texture
int vkr_present_crop(uint32_t tw, uint32_t th, const int crop[4], int32_t r[4]) {
    r[0] = 0; r[1] = 0; r[2] = (int32_t)tw; r[3] = (int32_t)th;
    if (!crop || !(crop[2] || crop[3])) return 1;
    if (crop[0] < 0 || crop[1] < 0 || crop[2] <= 0 || crop[3] <= 0 || (uint64_t)crop[0] + (uint64_t)crop[2] > tw || (uint64_t)crop[1] + (uint64_t)crop[3] > th) {
        VKR_RED_ONCE("present crop out of bounds: %d,%d %dx%d / source texture %ux%u", crop[0], crop[1], crop[2], crop[3], tw, th); return 0;
    }
    memcpy(r, crop, 4 * sizeof *r); return 1;
}

// ---------- the swapchain ----------
static int is_srgb(VkFormat f) { return f == VK_FORMAT_R8G8B8A8_SRGB || f == VK_FORMAT_B8G8R8A8_SRGB || f == VK_FORMAT_A8B8G8R8_SRGB_PACK32; }
static void swap_drop(void) {   // every submission that used it has completed (the caller waited); the presents too, here: a present's wait on its semaphore has no fence
    if (S.sc || S.done[0]) vkr_queue_idle();
    for (uint32_t i = 0; i < MAX_IMG; i++) { if (S.done[i]) vkDestroySemaphore(g_vk.dev, S.done[i], NULL); S.done[i] = VK_NULL_HANDLE; }
    for (uint32_t i = 0; i <= MAX_IMG; i++) { if (S.acq[i]) vkDestroySemaphore(g_vk.dev, S.acq[i], NULL); S.acq[i] = VK_NULL_HANDLE; S.acq_fence[i] = 0; }
    if (S.sc) vkDestroySwapchainKHR(g_vk.dev, S.sc, NULL);
    S.sc = VK_NULL_HANDLE; S.nimg = 0; S.acq_at = 0;
}
static int swap_make(int srgb) {
    vkr_wait_fence(mtl_last_fence());   // the old swapchain's images and semaphores are in no submission still running
    VkSurfaceCapabilitiesKHR cap;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_vk.phys, S.surface, &cap)) { VKR_RED_ONCE("the surface's capabilities could not be read"); return 0; }
    VkExtent2D e = cap.currentExtent;
    if (e.width == UINT32_MAX) e = (VkExtent2D){(uint32_t)(S.want_w > 0 ? S.want_w : 1280), (uint32_t)(S.want_h > 0 ? S.want_h : 720)};   // the window's size is ours to choose
    if (e.width < cap.minImageExtent.width) e.width = cap.minImageExtent.width;
    if (e.height < cap.minImageExtent.height) e.height = cap.minImageExtent.height;
    if (cap.maxImageExtent.width && e.width > cap.maxImageExtent.width) e.width = cap.maxImageExtent.width;
    if (cap.maxImageExtent.height && e.height > cap.maxImageExtent.height) e.height = cap.maxImageExtent.height;
    if (!e.width || !e.height) return 0;   // a minimized window: nothing to present to
    if (!(cap.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) { VKR_RED_ONCE("the surface's images take no transfer writes: presenting by a draw is not written"); return 0; }
    uint32_t nf = 0; vkGetPhysicalDeviceSurfaceFormatsKHR(g_vk.phys, S.surface, &nf, NULL);
    VkSurfaceFormatKHR *sf = calloc(nf ? nf : 1, sizeof *sf); vkGetPhysicalDeviceSurfaceFormatsKHR(g_vk.phys, S.surface, &nf, sf);
    // the texture's encoding first (the blit then copies bytes), RGBA before BGRA (the Switch's window formats are RGBA)
    static const VkFormat pref[2][4] = {{VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_B8G8R8A8_SRGB},
                                        {VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM}};
    VkSurfaceFormatKHR pick = nf ? sf[0] : (VkSurfaceFormatKHR){VK_FORMAT_UNDEFINED, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};
    int found = 0;
    for (int p = 0; p < 4 && !found; p++) for (uint32_t i = 0; i < nf; i++)
        if (sf[i].format == pref[srgb][p] && sf[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { pick = sf[i]; found = 1; break; }
    free(sf);
    if (pick.format == VK_FORMAT_UNDEFINED) { VKR_RED_ONCE("the surface offers no format"); return 0; }
    VkFormatProperties fp; vkGetPhysicalDeviceFormatProperties(g_vk.phys, pick.format, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) { VKR_RED_ONCE("swapchain format %d takes no blits: presenting by a draw is not written", pick.format); return 0; }
    if (is_srgb(pick.format) != srgb) VKR_RED_ONCE("the surface has no %s format: the present converts the picture's encoding", srgb ? "sRGB" : "UNORM");
    uint32_t n = cap.minImageCount + 1;
    if (n < 3) n = 3;
    if (cap.maxImageCount && n > cap.maxImageCount) n = cap.maxImageCount;
    if (n > MAX_IMG) n = MAX_IMG;
    VkCompositeAlphaFlagBitsKHR ca = cap.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR :
                                     cap.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR ? VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR :
                                     (VkCompositeAlphaFlagBitsKHR)(cap.supportedCompositeAlpha & -cap.supportedCompositeAlpha);
    // the picture as the window shows it: a rotated display is turned by the compositor (pre-rotating in the present, currentTransform, is not written)
    VkSurfaceTransformFlagBitsKHR tr = cap.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : cap.currentTransform;
    S.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | (cap.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    VkSwapchainKHR old = S.sc;
    VkSwapchainCreateInfoKHR ci = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, NULL, 0, S.surface, n, pick.format, pick.colorSpace, e, 1, S.usage,
                                   VK_SHARING_MODE_EXCLUSIVE, 0, NULL, tr, ca, VK_PRESENT_MODE_FIFO_KHR, VK_TRUE, old};
    VkSwapchainKHR sc;
    VkResult r = vkCreateSwapchainKHR(g_vk.dev, &ci, NULL, &sc);
    swap_drop();   // the old one goes either way (retired by oldSwapchain)
    if (r) { VKR_LOG("[RED] [vk] vkCreateSwapchainKHR %ux%u: %d", e.width, e.height, r); return 0; }
    S.sc = sc; S.fmt = pick.format; S.ext = e; S.srgb = srgb;
    S.nimg = MAX_IMG; vkGetSwapchainImagesKHR(g_vk.dev, sc, &S.nimg, S.img);
    VkSemaphoreCreateInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (uint32_t i = 0; i < S.nimg; i++) vkCreateSemaphore(g_vk.dev, &si, NULL, &S.done[i]);
    for (uint32_t i = 0; i <= S.nimg; i++) vkCreateSemaphore(g_vk.dev, &si, NULL, &S.acq[i]);
    S.made++; S.resized = 0;
    VKR_LOG("[vk] swapchain on the %s surface: %ux%u, %u images, format %d, FIFO", S.kind, e.width, e.height, S.nimg, pick.format);
    return 1;
}

// ---------- a present (vkr_submit.c mtl_present) ----------
// Pacing: FIFO shows each image for at least one refresh; a longer period (a 30 fps game's interval of 2) is kept by waiting before the acquire
static void pace(double period_s) {
    if (period_s <= 1.5 / 60.0 || !S.last_ns) return;
    uint64_t due = S.last_ns + (uint64_t)(period_s * 1e9) - 2000000ull, t = now_ns();   // 2 ms early: the acquire and the GPU take the rest
    if (t < due && due - t < 1000000000ull) { struct timespec ts = {(time_t)((due - t) / 1000000000ull), (long)((due - t) % 1000000000ull)}; nanosleep(&ts, NULL); }
}
// The swapchain image for this present: 1 with g_mu held (vkr_swap_present releases it), 0 when there is nothing to present to (no surface, a minimized window, the
// acquire failed): then the caller presents offscreen (no surface) or drops the frame
int vkr_swap_acquire(vkr_swap_frame *f, VkFormat src_fmt, double period_s) {
    memset(f, 0, sizeof *f);
    pthread_mutex_lock(&g_mu);
    if (!S.surface) { pthread_mutex_unlock(&g_mu); return 0; }
    f->surface = 1;
    int srgb = is_srgb(src_fmt);
    for (int tries = 0; tries < 2; tries++) {
        if ((!S.sc || S.resized || srgb != S.srgb) && !swap_make(srgb)) break;
        pace(period_s);
        uint32_t a = S.acq_at;
        if (S.acq_fence[a] && S.acq_fence[a] > vkr_completed()) vkr_wait_fence(S.acq_fence[a]);   // its last wait has run
        uint32_t idx = 0;
        VkResult r = vkAcquireNextImageKHR(g_vk.dev, S.sc, 1000000000ull, S.acq[a], VK_NULL_HANDLE, &idx);
        if (r == VK_ERROR_OUT_OF_DATE_KHR) { S.resized = 1; continue; }
        if (r == VK_TIMEOUT || r == VK_NOT_READY) { VKR_RED_ONCE("no swapchain image within a second: the frame is dropped"); break; }
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) { VKR_LOG("[RED] [vk] vkAcquireNextImageKHR: %d (the frame is dropped)", r); if (r == VK_ERROR_SURFACE_LOST_KHR) { vkr_wait_fence(mtl_last_fence()); swap_drop(); } break; }
        if (r == VK_SUBOPTIMAL_KHR) S.resized = 1;   // presented this time, remade at the next present
        S.acq_at = (a + 1) % (S.nimg + 1);
        f->acquired = 1; f->index = idx; f->acq_slot = a; f->wait = S.acq[a]; f->signal = S.done[idx]; f->image = S.img[idx];
        f->w = S.ext.width; f->h = S.ext.height; f->readback = (S.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0; f->fmt = S.fmt;
        return 1;
    }
    S.dropped++;
    pthread_mutex_unlock(&g_mu);
    return 0;
}
// The copy into the acquired image, in the open submission (the texture already in TRANSFER_SRC_OPTIMAL). to_src: leave the image in TRANSFER_SRC_OPTIMAL for a readback
// (the caller copies it, then calls vkr_swap_finish_layout); else it ends in PRESENT_SRC_KHR
void vkr_swap_record(VkCommandBuffer cb, const vkr_swap_frame *f, vkr_tex *x, const int crop[4], int flip, int to_src) {
    VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier2 b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, NULL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                               VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, f->image, all};
    VkDependencyInfo d = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, NULL, 0, 0, NULL, 0, NULL, 1, &b};
    vkCmdPipelineBarrier2(cb, &d);
    uint32_t tw = x->t.d.width, th = x->t.d.height;
    int32_t r[4], vp[4]; double pw, ph;
    int ok = vkr_present_crop(tw, th, crop, r);
    present_shape(tw, th, crop, &pw, &ph);
    vkr_present_viewport(pw, ph, f->w, f->h, vp);
    int full = ok && vp[0] == 0 && vp[1] == 0 && vp[2] == (int32_t)f->w && vp[3] == (int32_t)f->h;
    if (!full) { VkClearColorValue black = {{0, 0, 0, 1}}; vkCmdClearColorImage(cb, f->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &all); }
    if (ok && vp[2] > 0 && vp[3] > 0) {
        if (!full) { b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT; b.srcAccessMask = b.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT; b.oldLayout = b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; vkCmdPipelineBarrier2(cb, &d); }
        // lower-left origin: the texture is stored bottom row first, so its rows are read from the crop's end
        int32_t y0 = flip ? r[1] + r[3] : r[1], y1 = flip ? r[1] : r[1] + r[3];
        VkImageBlit bl = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{r[0], y0, 0}, {r[0] + r[2], y1, 1}},
                          {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{vp[0], vp[1], 0}, {vp[0] + vp[2], vp[1] + vp[3], 1}}};
        int same = r[2] == vp[2] && r[3] == vp[3];
        vkCmdBlitImage(cb, x->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, f->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, same ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
    }
    b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT; b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT; b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    if (to_src) { b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT; b.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT; b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; }
    else { b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT; b.dstAccessMask = 0; b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR; }
    vkCmdPipelineBarrier2(cb, &d);
}
void vkr_swap_finish_layout(VkCommandBuffer cb, const vkr_swap_frame *f) {
    VkImageMemoryBarrier2 b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, NULL, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0,
                               VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, f->image, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkDependencyInfo d = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, NULL, 0, 0, NULL, 0, NULL, 1, &b};
    vkCmdPipelineBarrier2(cb, &d);
}
// After the submission that waits for f->wait and signals f->signal was submitted (fence): the present queued, g_mu released. queue_mu: the caller's lock of the queue
void vkr_swap_present(vkr_swap_frame *f, uint64_t fence, pthread_mutex_t *queue_mu) {
    if (!f->acquired) return;
    S.acq_fence[f->acq_slot] = fence;
    VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, NULL, 1, &f->signal, 1, &S.sc, &f->index, NULL};
    pthread_mutex_lock(queue_mu);
    VkResult r = vkQueuePresentKHR(g_vk.queue, &pi);
    pthread_mutex_unlock(queue_mu);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) S.resized = 1;
    else if (r) VKR_LOG("[RED] [vk] vkQueuePresentKHR: %d", r);
    S.presents++; S.last_ns = now_ns();
    f->acquired = 0;
    pthread_mutex_unlock(&g_mu);
}

// ---------- the surface ----------
static void surface_drop(void) {   // g_mu held
    if (!S.surface) return;
    vkr_wait_fence(mtl_last_fence());
    swap_drop();
    vkDestroySurfaceKHR(g_vk.inst, S.surface, NULL);
    VKR_LOG("[vk] the %s surface is gone: presents are offscreen until the next one", S.kind);
    S.surface = VK_NULL_HANDLE; S.kind = NULL;
}
static int surface_set(VkSurfaceKHR s, const char *kind, int w, int h) {
    VkBool32 ok = VK_FALSE;
    if (vkGetPhysicalDeviceSurfaceSupportKHR) vkGetPhysicalDeviceSurfaceSupportKHR(g_vk.phys, g_vk.qfam, s, &ok);
    if (!ok) { VKR_LOG("[RED] [vk] queue family %u cannot present to the %s surface", g_vk.qfam, kind); vkDestroySurfaceKHR(g_vk.inst, s, NULL); return 0; }
    pthread_mutex_lock(&g_mu);
    surface_drop();
    S.surface = s; S.kind = kind; S.want_w = w; S.want_h = h; S.resized = 1; S.last_ns = 0;
    pthread_mutex_unlock(&g_mu);
    VKR_LOG("[vk] a %s surface, %dx%d: the swapchain is made at the next present", kind, w, h);
    return 1;
}
int vkr_front_surface_android(void *anative_window, int width, int height) {
#ifdef __ANDROID__
    if (!anative_window || !vkr_init()) return 0;
    if (!g_vk.android || !g_vk.swapchain) { VKR_LOG("[RED] [vk] no VK_KHR_android_surface or VK_KHR_swapchain: nothing is shown"); return 0; }
    vkr_pfn_create_android_surface make = (vkr_pfn_create_android_surface)g_vk.gipa(g_vk.inst, "vkCreateAndroidSurfaceKHR");
    if (!make) { VKR_LOG("[RED] [vk] no vkCreateAndroidSurfaceKHR"); return 0; }
    vkr_android_surface_info ci = {VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR, NULL, 0, (struct ANativeWindow *)anative_window};
    VkSurfaceKHR s;
    VkResult r = make(g_vk.inst, &ci, NULL, &s);   // the surface holds a reference on the window until it is destroyed (VK_KHR_android_surface)
    if (r) { VKR_LOG("[RED] [vk] vkCreateAndroidSurfaceKHR: %d", r); return 0; }
    return surface_set(s, "android", width, height);
#else
    (void)anative_window; (void)width; (void)height;
    VKR_RED_ONCE("vkr_front_surface_android: not an Android build");
    return 0;
#endif
}
void vkr_front_surface_lost(void) {
    if (!vkr_init()) return;
    pthread_mutex_lock(&g_mu);
    surface_drop();
    pthread_mutex_unlock(&g_mu);
}
void vkr_front_resize(int width, int height) {
    pthread_mutex_lock(&g_mu);
    if (width != S.want_w || height != S.want_h) { S.want_w = width; S.want_h = height; S.resized = 1; }
    pthread_mutex_unlock(&g_mu);
}
int vkr_present_has_surface(void) { pthread_mutex_lock(&g_mu); int on = S.surface != VK_NULL_HANDLE; pthread_mutex_unlock(&g_mu); return on; }

// Tests: a headless surface (VK_EXT_headless_surface) of that size, as a front end's window. 1 = set
int vkr_test_surface_headless(int width, int height) {
    if (!vkr_init() || !g_vk.headless || !g_vk.swapchain) { VKR_LOG("[RED] [vk] no VK_EXT_headless_surface or VK_KHR_swapchain on this machine"); return 0; }
    VkHeadlessSurfaceCreateInfoEXT ci = {VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT};
    VkSurfaceKHR s;
    if (vkCreateHeadlessSurfaceEXT(g_vk.inst, &ci, NULL, &s)) return 0;
    return surface_set(s, "headless", width, height);
}
// Tests: the swapchain as it is (0 = none) and the counts of presents, swapchains made and frames dropped
void vkr_test_swapchain(uint32_t *w, uint32_t *h, uint64_t *presents, uint64_t *made, uint64_t *dropped) {
    pthread_mutex_lock(&g_mu);
    *w = S.sc ? S.ext.width : 0; *h = S.sc ? S.ext.height : 0; *presents = S.presents; *made = S.made; *dropped = S.dropped;
    pthread_mutex_unlock(&g_mu);
}
