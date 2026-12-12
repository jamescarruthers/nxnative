// Guest Vulkan on a real Vulkan driver (Linux and Android): the pass-through layer. A game that renders with Vulkan on the console calls the entry points registered here (the
// host's import table, hle.h swhle, as dm/gfx/vk/hle_vk.m registers the same names on Apple platforms); most calls go straight to the device's driver with the guest's own
// structures, and the layer keeps only what the console's driver does differently from the phone's: the dispatchable handles the guest holds, the device the guest is told about
// (a Tegra X1's identity, the features and extensions the shared device has enabled), the memory the guest maps (pages placed where the guest can reach them, imported or copied),
// the console's window system (VK_NN_vi_surface and its swapchain), presented through the Vulkan replay's swapchain on the front end's window (dm/gfx/vkr/vkr_present.c).
// VKPASS.md beside this file is the design note and the entry-point table (vkp_coverage.py checks it).
// One VkDevice: the replay's (dm/gfx/vkr, vkr_init). This layer adds no file to vkr: it calls vkr through vkr.h only (VKPASS.md, "Sharing with vkr").
#pragma once
#if defined(__APPLE__)
#error "dm/gfx/vkp is guest Vulkan for Android and Linux; Apple platforms build dm/gfx/vk/hle_vk.m"
#endif
#include "../vkr/vkr.h"
#include "../../host/hle.h"
#include <vulkan/vulkan_vi.h>
#include <stdlib.h>
#include <string.h>

// ---------- logging ----------
// One red line per call site (VKR_RED_ONCE's form, with this layer's prefix); a log line when DM_VK_LOG is set
#define VKP_RED_ONCE(...) do { static _Atomic int once_; if (!atomic_exchange(&once_, 1)) vkr_log("[RED] [vkp] " __VA_ARGS__); } while (0)
#define VKP_LOG(...) vkr_log("[vkp] " __VA_ARGS__)
extern int g_vkp_log;
#define VKP_OLOG(...) do { if (g_vkp_log) VKP_LOG(__VA_ARGS__); } while (0)

// ---------- registration ----------
// VKP(name, kind, ret, params...): a guest entry point, checked against its PFN_ type and registered in the host's import table under its own name. kind says what the layer
// does with it, for vkp_coverage.py (the C code ignores it): PASS straight to the driver (dispatchable handles unwrapped, allocation callbacks dropped), OWN answered by the
// layer itself, PARTIAL done with a gap its VKP_WHY line names, TODO not done (vkp_todo: one red line, an error result).
// VKPB: the same, run on the thread's big host stack (hle_bigstack.c), for calls that reach the driver beyond recording a command (a guest stack can be 8 KB; a pipeline
// compile is not). Up to 16 parameters, as HLE_FORCE (the stack arguments past the eighth are copied by dm_bigstack_enter_n).
#define VKP(name, kind, ret, ...)                                                                \
    static ret h_##name(__VA_ARGS__);                                                            \
    static const PFN_##name chk_##name __attribute__((unused)) = h_##name;                       \
    DM_REGISTER("swhle", hle_ent, e_##name, {#name, (void *)h_##name});                          \
    static ret h_##name(__VA_ARGS__)
#if defined(VKP_DIRECT_ENTRY)
// the tests (dm/gfx/tests/Makefile.linux, any architecture): no guest threads, no big stacks; the stub goes straight to the implementation
#define VKP_BS_STUB(cname, n) __asm__(".text\n.p2align 4\n.type " #cname "_bs, %function\n" #cname "_bs:\n" VKP_JUMP " " #cname "\n");
#if defined(__aarch64__)
#define VKP_JUMP "    b"
#else
#define VKP_JUMP "    jmp"
#endif
#elif defined(__aarch64__)
#define VKP_BS_STUB(cname, n)                                                                    \
    __asm__(".text\n.p2align 2\n.type " #cname "_bs, %function\n" #cname "_bs:\n"               \
            "    adrp x16, " #cname "\n    add x16, x16, :lo12:" #cname "\n"                    \
            ".if " HLE_STR(n) " > 8\n    mov x17, #(((" HLE_STR(n) " - 8) * 8 + 15) & ~15)\n"     \
            "    b dm_bigstack_enter_n\n.else\n    b dm_bigstack_enter\n.endif\n");
#else
#error "dm/gfx/vkp: the big-stack entry is written for arm64 (the host); a test build defines VKP_DIRECT_ENTRY"
#endif
#define VKPB(name, kind, ret, ...)                                                               \
    _Static_assert(HLE_NARG(__VA_ARGS__) <= 16, #name ": more parameters than the big-stack entry carries over"); \
    static ret h_##name(__VA_ARGS__) __attribute__((used));                                      \
    static const PFN_##name chk_##name __attribute__((unused)) = h_##name;                       \
    extern const char h_##name##_bs[];                                                           \
    VKP_BS_STUB(h_##name, HLE_NARG(__VA_ARGS__))                                                 \
    DM_REGISTER("swhle", hle_ent, e_##name, {#name, (void *)h_##name##_bs});                     \
    static ret h_##name(__VA_ARGS__)
// The reason a PARTIAL entry point is partial (read by vkp_coverage.py; nothing in C)
#define VKP_WHY(name, why)
// A TODO entry point: one red line per name, at its first call
void vkp_todo(const char *name, const char *why);

// ---------- the driver's entry points this layer calls (loaded from the shared device; vkr.h's own globals are the replay's) ----------
#define VKP_DEV_FNS(X) \
    X(vkAllocateMemory) X(vkFreeMemory) X(vkMapMemory) X(vkUnmapMemory) X(vkFlushMappedMemoryRanges) X(vkInvalidateMappedMemoryRanges) \
    X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkGetBufferMemoryRequirements2) X(vkBindBufferMemory) \
    X(vkCreateBufferView) X(vkDestroyBufferView) X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkGetImageMemoryRequirements2) \
    X(vkGetImageSubresourceLayout) X(vkBindImageMemory) X(vkCreateImageView) X(vkDestroyImageView) X(vkCreateSampler) X(vkDestroySampler) \
    X(vkCreateDescriptorSetLayout) X(vkDestroyDescriptorSetLayout) X(vkCreateDescriptorPool) X(vkResetDescriptorPool) X(vkDestroyDescriptorPool) \
    X(vkAllocateDescriptorSets) X(vkFreeDescriptorSets) X(vkUpdateDescriptorSets) X(vkCreateDescriptorUpdateTemplate) X(vkDestroyDescriptorUpdateTemplate) \
    X(vkUpdateDescriptorSetWithTemplate) X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout) X(vkCreateRenderPass) X(vkDestroyRenderPass) \
    X(vkCreateFramebuffer) X(vkDestroyFramebuffer) X(vkCreateShaderModule) X(vkDestroyShaderModule) X(vkCreatePipelineCache) X(vkDestroyPipelineCache) \
    X(vkGetPipelineCacheData) X(vkMergePipelineCaches) X(vkCreateGraphicsPipelines) X(vkCreateComputePipelines) X(vkDestroyPipeline) \
    X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkResetCommandPool) X(vkAllocateCommandBuffers) X(vkFreeCommandBuffers) \
    X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkResetCommandBuffer) \
    X(vkCreateEvent) X(vkDestroyEvent) X(vkGetEventStatus) X(vkSetEvent) X(vkResetEvent) \
    X(vkCreateFence) X(vkDestroyFence) X(vkResetFences) X(vkGetFenceStatus) X(vkWaitForFences) \
    X(vkCreateQueryPool) X(vkDestroyQueryPool) X(vkGetQueryPoolResults) X(vkCreateSemaphore) X(vkDestroySemaphore) \
    X(vkWaitSemaphores) X(vkGetSemaphoreCounterValue) X(vkQueueSubmit) X(vkQueueWaitIdle) X(vkDeviceWaitIdle) \
    X(vkCmdBeginRenderPass) X(vkCmdEndRenderPass) X(vkCmdNextSubpass) X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) X(vkCmdBindVertexBuffers) \
    X(vkCmdBindVertexBuffers2) X(vkCmdBindIndexBuffer) X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdSetViewportWithCount) X(vkCmdSetScissorWithCount) \
    X(vkCmdSetCullMode) X(vkCmdSetFrontFace) X(vkCmdSetPrimitiveTopology) X(vkCmdSetDepthTestEnable) X(vkCmdSetDepthWriteEnable) X(vkCmdSetDepthCompareOp) \
    X(vkCmdSetDepthBoundsTestEnable) X(vkCmdSetStencilTestEnable) X(vkCmdSetStencilOp) X(vkCmdDraw) X(vkCmdDrawIndexed) X(vkCmdDrawIndirect) \
    X(vkCmdDrawIndexedIndirect) X(vkCmdDispatch) X(vkCmdDispatchIndirect) X(vkCmdDispatchBase) X(vkCmdCopyBuffer) X(vkCmdCopyBufferToImage) \
    X(vkCmdCopyImageToBuffer) X(vkCmdCopyImage) X(vkCmdBlitImage) X(vkCmdResolveImage) X(vkCmdFillBuffer) X(vkCmdUpdateBuffer) X(vkCmdClearAttachments) \
    X(vkCmdClearColorImage) X(vkCmdClearDepthStencilImage) X(vkCmdSetBlendConstants) X(vkCmdSetDepthBias) X(vkCmdSetLineWidth) X(vkCmdSetDepthBounds) \
    X(vkCmdSetDeviceMask) X(vkCmdSetStencilCompareMask) X(vkCmdSetStencilWriteMask) X(vkCmdSetStencilReference) X(vkCmdSetEvent) X(vkCmdResetEvent) \
    X(vkCmdWaitEvents) X(vkCmdExecuteCommands) X(vkCmdCopyQueryPoolResults) X(vkCmdPushConstants) X(vkCmdResetQueryPool) X(vkCmdWriteTimestamp) \
    X(vkCmdBeginQuery) X(vkCmdEndQuery) X(vkCmdPipelineBarrier) X(vkCmdPipelineBarrier2)
#define VKP_INST_FNS(X) X(vkGetPhysicalDeviceFeatures) X(vkGetPhysicalDeviceFormatProperties) X(vkGetPhysicalDeviceImageFormatProperties) \
    X(vkGetPhysicalDeviceImageFormatProperties2) X(vkGetPhysicalDeviceExternalBufferProperties)
typedef struct {
#define VKP_MEMBER(f) PFN_##f f;
    VKP_DEV_FNS(VKP_MEMBER) VKP_INST_FNS(VKP_MEMBER)
#undef VKP_MEMBER
} vkp_fns;
extern vkp_fns VP;
int vkp_up(void);                  // the shared device is up and this layer's table loaded (once; vkr_init first). 0 = no Vulkan device: a red line said why

// ---------- dispatchable handles the guest holds (their first word is where a loader keeps its dispatch table; nothing reads it here) ----------
typedef struct vkp_instance { void *loader; uint32_t api; } vkp_instance;
typedef struct vkp_phys { void *loader; } vkp_phys;
typedef struct vkp_device { void *loader; VkDevice h; VkPhysicalDeviceFeatures asked; } vkp_device;
typedef struct vkp_queue { void *loader; VkQueue h; uint32_t family, index; } vkp_queue;
typedef struct vkp_cmdpool vkp_cmdpool;
typedef struct vkp_cmd { void *loader; VkCommandBuffer h; vkp_cmdpool *pool; struct vkp_cmd *prev, *next; } vkp_cmd;
struct vkp_cmdpool { VkCommandPool h; pthread_mutex_t mu; vkp_cmd *cbs; };   // a non-dispatchable handle the layer wraps: it owns its command buffers' wrappers
#define VKP_DEV(d) (((vkp_device *)(void *)(d))->h)
#define VKP_CB(c) (((vkp_cmd *)(void *)(c))->h)
#define VKP_Q(q) (((vkp_queue *)(void *)(q))->h)
#define VKP_POOL(p) (((vkp_cmdpool *)(void *)(p))->h)

// ---------- the device the guest is told about (vkp_dev.c) ----------
extern vkp_phys g_vkp_phys;
enum { VKP_GTYPES = 3 };                                     // the console's memory types: device-local; and host-visible coherent, uncached and cached
extern const VkMemoryPropertyFlags vkp_gtype_flags[VKP_GTYPES];
int vkp_host_has_bc(void);                                   // the shared device has textureCompressionBC enabled

// ---------- memory (vkp_mem.c) ----------
// A VkDeviceMemory the guest holds is a vkp_mem. Device-local memory (the console's type 0, never mapped) is the driver's own allocation ("direct"); host-visible memory gets
// pages the guest can reach (below 2^39, as a Switch's addresses are) behind one interface with two backings, chosen per allocation by DM_VK_POOL as vkr_pool.c chooses a pool's:
//   import  VK_EXT_external_memory_host: the driver's memory is the guest pages themselves (zero-copy, coherent both ways)
//   copy    the driver's own host-visible memory, beside the guest pages: before a submission the guest pages are copied in (once every earlier submission completed);
//           when the guest can learn that work completed (a fence, an idle wait, an event or query read) the bytes the GPU changed since the copy-in are merged back, byte by
//           byte, into the guest pages, so a CPU write made meanwhile to other bytes is kept
typedef struct vkp_mem vkp_mem;
typedef struct {
    const char *name;
    int (*alloc)(vkp_mem *m);          // 1 = m->h and m->guest are made
    void (*free)(vkp_mem *m);
    void (*sync_in)(vkp_mem *m);       // the GPU is idle and about to run work: it must see what the guest wrote
    void (*sync_out)(vkp_mem *m);      // GPU work completed: the guest must see what it wrote
} vkp_backing;
struct vkp_mem {
    VkDeviceMemory h; VkDeviceSize size; uint32_t gtype, htype; const vkp_backing *back;   // back NULL = direct (device-local, not mappable)
    uint8_t *guest; size_t guest_len;   // the guest-visible pages (host-visible types)
    void *dev; uint8_t *snap;           // copy backing: the driver's mapping of its memory, and the bytes the last copy-in put there
    int mapped;                         // the guest has mapped it at least once (only such memory is copied)
    struct vkp_mem *next;               // the list of copy-backed memory
};
const char *vkp_mem_mode(void);                              // DM_VK_POOL, as vkr_pool_mode: "import", "copy" or "auto"
int vkp_mem_import_ready(void);                              // buffers are made importable (VK_EXT_external_memory_host and the mode allow it)
int vkp_mem_copying(void);                                   // some memory has the copy backing and has been mapped
void vkp_mem_sync_in_all(void);                              // the GPU is idle: copy-backed memory is copied in
void vkp_mem_sync_out_all(void);                             // completed work's writes merged into the guest pages
void *vkp_guest_pages(size_t len);                           // zeroed read-write pages below 2^39 (NULL = none); vkp_guest_pages_free gives them back
void vkp_guest_pages_free(void *p, size_t len);
uint32_t vkp_mem_gbits(uint32_t host_bits, int image, int linear);   // the guest memory types a resource of these host memory type bits can be bound to
void vkp_image_note(VkImage img, int linear);                 // a guest image made (vkCreateImage, the swapchain's)
int vkp_image_bind(VkImage img, vkp_mem *m, VkDeviceSize off);   // binds an image to guest memory (its own device memory when the guest memory is not where it can live)
void vkp_image_forget(VkImage img);                           // destroyed: its own memory, if any, freed

// ---------- the queue (vkp_queue.c) ----------
// Every submission of this layer signals its timeline semaphore with the next value; the queue lock is held around every use of the shared VkQueue from this layer
extern pthread_mutex_t g_vkp_qmu;
uint64_t vkp_submit_locked(uint32_t n, const VkSubmitInfo *si, VkFence fence, VkResult *res);   // g_vkp_qmu held; returns the timeline value it will reach
void vkp_wait_value(uint64_t v);                             // the timeline reached v
uint64_t vkp_last_value(void);                               // the value of the last submission so far
uint64_t vkp_done_value(void);
void vkp_observe(void);                                      // the guest may learn of completed work now: merge copy-backed memory
// One-shot command buffers of the layer's own (the presents' copies): begin, then end and submit with the given waits and signals; returns the timeline value
VkCommandBuffer vkp_once_begin(void);
uint64_t vkp_once_submit(VkCommandBuffer cb, uint32_t nwait, const VkSemaphore *wait, const VkPipelineStageFlags *stages, uint32_t nsig, const VkSemaphore *sig);

// ---------- the window system (vkp_wsi.c) ----------
int vkp_screen(uint8_t **rgba, uint32_t *w, uint32_t *h, uint64_t *count);   // tests: the last presented picture (offscreen or read back from the swapchain), RGBA8
