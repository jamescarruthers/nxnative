// Vulkan replay layer (Android; developed and tested on Linux against Mesa's lavapipe): the internal interface of dm/gfx/vkr. It implements the replay interface the record layer
// calls (dm/gfx/nvn/nvn_mtl.h and the mtl_* declarations of nvn_obj.h), as nvn_mtl.m does on Metal, for the same record stream (nvn_obj.h). VULKAN.md beside this file lists what is
// implemented, op by op and function by function (vkr_coverage.py checks it), the device features the layer asks for, and the order of the next steps.
// Completion convention (nvn_mtl.h): every effect of "GPU completion" a guest can see (a sync object ready, an event value, a counter, a downloaded pool range) happens only after the
// Vulkan submission has completed, on the completion thread (vkr_submit.c), and only then is the fence published (mtl_completed_fence).
#pragma once
#if defined(__APPLE__)
#error "dm/gfx/vkr is the Vulkan replay for Android and Linux; Apple platforms build nvn_mtl.m"
#endif
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>   // the repository's headers (dm/third_party/vulkan-headers); the Android surface will add vulkan_android.h
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include "../nvn/nvn_obj.h"
#include "../nvn/nvn_mtl.h"

// ---------- logging ----------
void vkr_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define VKR_LOG(...) vkr_log(__VA_ARGS__)
// A red line once per call site: something the replay does not do (yet) or a request it refuses
#define VKR_RED_ONCE(...) do { static _Atomic int once_; if (!atomic_exchange(&once_, 1)) vkr_log("[RED] [vk] " __VA_ARGS__); } while (0)
// An interface function the Vulkan replay does not implement yet: one red line at its first call. vkr_coverage.py reads these markers (VKR_TODO / VKR_PARTIAL / VKR_NOOP)
#define VKR_TODO(name) VKR_RED_ONCE("%s is not implemented on Vulkan yet", name)
// Implemented in part: the reason says what is missing (one red line at the first call that reaches the missing part is the caller's job)
#define VKR_PARTIAL(name, why) ((void)0)
// Nothing to do on Vulkan by design (a Metal-only statistic, a tuning knob of the Metal present path): the reason is the comment beside it
#define VKR_NOOP(name, why) ((void)0)

// ---------- the Vulkan entry points (loaded at run time: Android's libvulkan exports only Vulkan 1.1, the rest come from vkGetDeviceProcAddr) ----------
#define VKR_GLOBAL_FNS(X) X(vkCreateInstance) X(vkEnumerateInstanceVersion) X(vkEnumerateInstanceExtensionProperties)
#define VKR_INSTANCE_FNS(X) X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceProperties2) \
    X(vkGetPhysicalDeviceFeatures2) X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceFormatProperties) \
    X(vkEnumerateDeviceExtensionProperties) X(vkCreateDevice) X(vkGetDeviceProcAddr)
#define VKR_DEVICE_FNS(X) X(vkDestroyDevice) X(vkGetDeviceQueue) X(vkQueueSubmit2) X(vkQueueWaitIdle) X(vkDeviceWaitIdle) \
    X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkResetCommandPool) X(vkAllocateCommandBuffers) X(vkFreeCommandBuffers) X(vkBeginCommandBuffer) X(vkEndCommandBuffer) \
    X(vkCreateSemaphore) X(vkDestroySemaphore) X(vkWaitSemaphores) X(vkSignalSemaphore) X(vkGetSemaphoreCounterValue) \
    X(vkAllocateMemory) X(vkFreeMemory) X(vkMapMemory) X(vkUnmapMemory) X(vkFlushMappedMemoryRanges) X(vkInvalidateMappedMemoryRanges) \
    X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) \
    X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) X(vkCreateImageView) X(vkDestroyImageView) \
    X(vkCreateSampler) X(vkDestroySampler) X(vkCreateShaderModule) X(vkDestroyShaderModule) \
    X(vkCreateDescriptorSetLayout) X(vkDestroyDescriptorSetLayout) X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout) \
    X(vkCreateGraphicsPipelines) X(vkDestroyPipeline) X(vkCreateDescriptorPool) X(vkDestroyDescriptorPool) X(vkResetDescriptorPool) \
    X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) \
    X(vkCmdPipelineBarrier2) X(vkCmdBeginRendering) X(vkCmdEndRendering) X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) \
    X(vkCmdBindVertexBuffers2) X(vkCmdBindIndexBuffer) X(vkCmdDraw) X(vkCmdDrawIndexed) \
    X(vkCmdSetViewportWithCount) X(vkCmdSetScissorWithCount) X(vkCmdSetCullMode) X(vkCmdSetFrontFace) X(vkCmdSetPrimitiveTopology) \
    X(vkCmdSetDepthTestEnable) X(vkCmdSetDepthWriteEnable) X(vkCmdSetDepthCompareOp) X(vkCmdSetDepthBoundsTestEnable) X(vkCmdSetStencilTestEnable) \
    X(vkCmdSetStencilOp) X(vkCmdSetStencilCompareMask) X(vkCmdSetStencilWriteMask) X(vkCmdSetStencilReference) X(vkCmdSetDepthBias) X(vkCmdSetDepthBiasEnable) \
    X(vkCmdSetPrimitiveRestartEnable) X(vkCmdSetRasterizerDiscardEnable) X(vkCmdSetBlendConstants) X(vkCmdSetLineWidth) X(vkCmdSetDepthBounds) \
    X(vkCmdClearAttachments) X(vkCmdClearColorImage) X(vkCmdClearDepthStencilImage) X(vkCmdCopyBuffer) X(vkCmdCopyBufferToImage) X(vkCmdCopyImageToBuffer) \
    X(vkCmdCopyImage) X(vkCmdFillBuffer) X(vkCmdUpdateBuffer) X(vkCmdDrawIndirect) X(vkCmdDrawIndexedIndirect) X(vkCmdBlitImage) X(vkCmdResolveImage)
#define VKR_OPTIONAL_DEVICE_FNS(X) X(vkGetMemoryHostPointerPropertiesEXT)
#define VKR_DECL(f) extern PFN_##f f;
VKR_GLOBAL_FNS(VKR_DECL) VKR_INSTANCE_FNS(VKR_DECL) VKR_DEVICE_FNS(VKR_DECL) VKR_OPTIONAL_DEVICE_FNS(VKR_DECL)
#undef VKR_DECL

// ---------- the device (vkr_device.c) ----------
typedef struct {
    VkInstance inst; VkPhysicalDevice phys; VkDevice dev; VkQueue queue; uint32_t qfam;
    VkPhysicalDeviceProperties props; VkPhysicalDeviceMemoryProperties mem;
    // what the device offers of what the layer asks for (the table vkr_features in vkr_device.c; each is enabled when offered)
    int emh, dcc, u8, cbc, logic_op, dual_src, independent_blend, depth_clamp, fill_non_solid, depth_bounds, aniso, bc, astc, wide_lines, depth_bias_clamp, mirror_clamp;
    VkDeviceSize import_align;   // minImportedHostPointerAlignment (VK_EXT_external_memory_host), 0 without the extension
} vkr_dev;
extern vkr_dev g_vk;
int vkr_init(void);                       // once; 1 = a device is up. The replay functions call it themselves (mtl_init is not called by every host)
uint32_t vkr_mem_type(uint32_t bits, VkMemoryPropertyFlags want);   // a memory type of these bits with these properties, UINT32_MAX = none
// A buffer with its own memory (device-local or host-visible as asked); map: host-visible memory is mapped here
typedef struct { VkBuffer buf; VkDeviceMemory mem; void *map; VkDeviceSize size; } vkr_buffer;
int vkr_buffer_make(vkr_buffer *b, VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags props);
void vkr_buffer_drop(vkr_buffer *b);
#define VKR_BUF_ALL (VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | \
                     VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | \
                     VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT)
// The required-features table (vkr_device.c): the probe key of dm/android/probes/vk_features.c, how much the layer needs it, and what for
enum { VKR_REQUIRED, VKR_WANTED, VKR_OPTIONAL };
typedef struct { const char *key; int level; const char *use; } vkr_feature;
extern const vkr_feature vkr_features[];
extern const unsigned vkr_nfeatures;

// ---------- memory pools (vkr_pool.c) ----------
// A pool's Vulkan buffer over its guest range [base, base + size): GPU address = CPU address, as on Metal. The backing is one of two (DM_VK_POOL, vkr_pool.c):
// import (VK_EXT_external_memory_host: the guest pages themselves, zero-copy) or copy (device memory of its own, filled from guest memory at each submission's start and
// the ranges the GPU wrote copied back at its completion)
typedef struct vkr_pool vkr_pool;
typedef struct {
    const char *name;
    int (*create)(vkr_pool *p);                 // 1 = backed
    void (*destroy)(vkr_pool *p);
    void (*before_submit)(vkr_pool *p);         // the submission is about to run: the GPU must see what the CPU wrote
    void (*after_complete)(vkr_pool *p, uint64_t off, uint64_t n);   // the GPU wrote [off, off + n) and has completed: the CPU must see it
} vkr_backing;
struct vkr_pool {
    uint8_t *base; uint64_t size; uint32_t flags;
    VkBuffer buf; VkDeviceMemory mem; void *map; const vkr_backing *back;
    uint64_t gen;                                // creation counter: a recycled address range is a new pool
};
int vkr_pool_find(uint64_t addr, uint64_t len, vkr_pool **out, uint64_t *off);   // the pool holding [addr, addr + len); 1 = found (len 0 = one byte)
void vkr_pool_note_gpu_write(uint64_t addr, uint64_t n);   // a recorded GPU write to guest memory in the open submission: copied back at completion (copy backing)
void vkr_pools_before_submit(void);
const char *vkr_pool_mode(void);
void vkr_pool_set_mode(const char *mode);   // tests: the backing for pools created from now on ("import", "copy", "auto"; NULL = DM_VK_POOL again)

// ---------- formats (vkr_format.c) ----------
enum { VKR_FMT_NONE, VKR_FMT_EXACT, VKR_FMT_SUBST };
typedef struct {
    int nvn; const char *name;
    VkFormat tex, alt, vtx;          // texture / render target format, an alternative when the device lacks it, vertex attribute format (VK_FORMAT_UNDEFINED = none)
    uint8_t kind, vkind;             // VKR_FMT_* for the texture and the vertex use
    uint8_t swz[4];                  // component mapping from the Vulkan format's channels to NVN's (VkComponentSwizzle), {0} = identity
    uint8_t upload;                  // 0 the storage bytes are the Vulkan format's; 1 they need a conversion on upload that is not written yet (red)
    const char *note;
} vkr_format;
const vkr_format *vkr_fmt(int nvn_format);   // NULL = not an NVN format
VkFormat vkr_fmt_tex(int nvn_format, VkFormatFeatureFlags need);   // the format to make a texture of it with, as the device supports it; UNDEFINED with a red line when none
int vkr_fmt_is_depth(VkFormat f), vkr_fmt_has_stencil(VkFormat f), vkr_fmt_has_depth(VkFormat f);
VkComponentMapping vkr_fmt_mapping(int nvn_format, VkFormat vk_format);
void vkr_fmt_init(void);

// ---------- textures and samplers (vkr_tex.c) ----------
typedef struct vkr_tex {
    uint64_t serial; tex_t t;                    // the texture as initialized (a copy: the game may move its object)
    VkImage img; VkDeviceMemory mem; VkImageView view; VkFormat fmt; VkImageAspectFlags aspect;
    VkImageLayout layout;                        // one layout for every subresource (transitions take the whole image)
    int live, pins, gpu_written, cpu_dirty, uploaded, upload_red;
    uint64_t last_fence;                          // the last submission that used it: its image goes only once that completed
    struct vkr_tex *next_dead;
} vkr_tex;
vkr_tex *vkr_tex_get(const tex_t *t);            // the host texture of a texture (made at first use); NULL with a red line when it cannot be made
vkr_tex *vkr_tex_by_serial(uint64_t serial);
// Prepare for a use in the open command buffer: its content uploaded from guest storage when the CPU wrote it, then moved to layout (barrier). Needs no render pass open
void vkr_tex_use(VkCommandBuffer cb, vkr_tex *x, VkImageLayout layout);
VkImageView vkr_tex_view(vkr_tex *x, const view_t *v);   // a view for sampling (cached per texture and view)
VkImageView vkr_tex_view2(vkr_tex *x, const view_t *v, int attach);   // attach: a render-target view (one level, identity mapping)
// A view for sampling of the view type a shader declares (-1 = the texture's target): the translator declares, for example, a 2D array for a 2D texture
VkImageView vkr_tex_view3(vkr_tex *x, const view_t *v, int attach, int view_type);
typedef struct { int live; const tex_t *t; tex_t copy; view_t view; int has_view; } vkr_reg_tex;
int vkr_reg_tex_get(int slot, vkr_reg_tex *out);   // a copy of what is registered at that slot; 0 = nothing
VkSampler vkr_sampler_at(int slot);              // the sampler registered at that slot; VK_NULL_HANDLE when none
VkSampler vkr_default_sampler(void);
void vkr_tex_collect(uint64_t completed);        // free textures released and no longer in flight

// ---------- shaders and programs (vkr_shader.c) ----------
enum { VKR_STAGES = 5 };                          // vertex, fragment, geometry, tessellation control, tessellation evaluation (NVN stage order); compute is stage 5
enum { VKR_BIND_NONE, VKR_BIND_CBUF, VKR_BIND_C1, VKR_BIND_DRVCB, VKR_BIND_SUPPORT, VKR_BIND_TEX, VKR_BIND_SAMP_TEX, VKR_BIND_OTHER };
typedef struct { int kind, reg, set, binding, count, view_type; VkDescriptorType type; char kind_name[16]; } vkr_binding;   // view_type: the image view type its declaration needs (-1 = not an image)
typedef struct {
    int stage; char key[17]; VkShaderModule mod; VkShaderStageFlagBits vk_stage;
    vkr_binding *b; int nb;
    uint32_t vin_mask;                            // vertex shader: input locations it reads
    int depth_spec;                               // the module has the DMSH_VK_SPEC_DEPTH_GL specialization constant
    vkr_buffer c1; int has_c1;
} vkr_shader;
typedef struct {
    uint64_t serial; int ok; vkr_shader *sh[VKR_STAGES];
    VkDescriptorSetLayout set_layout[VKR_STAGES]; VkPipelineLayout layout;
} vkr_prog;
vkr_prog *vkr_prog_get(const prog_t *p);         // NULL when a stage's shader is missing (one red line per key)
int vkr_prog_set_of(const vkr_prog *p, int stage);   // the descriptor set of a stage's resources, -1 = none
const char *vkr_shader_dir(void);                  // where the Vulkan shader library is (DM_MSL_DIR/v-<DMSH_CHAIN>-<DMSH_VK_CHAIN>)
void vkr_shader_set_dir(const char *dir);         // tests

// ---------- pipelines (vkr_pipe.c) ----------
typedef struct {
    uint64_t prog;                                // program serial
    uint32_t ncolor; VkFormat color[8]; VkFormat depth, stencil; uint32_t samples;
    uint32_t vin_n; struct { uint8_t loc, binding; uint16_t off; VkFormat fmt; } vin[16];
    uint32_t vbind_mask; uint32_t vdiv[16];       // streams used, their instance divisor (0 = per vertex)
    uint8_t topo_class, poly_mode, depth_clamp, logic_en, logic_op, depth_gl, alpha_to_coverage, depth_dcc;   // depth_dcc: NVN's GL depth by depth clip control, else the shaders' DMSH_VK_SPEC_DEPTH_GL
    uint32_t blend[8][2];                         // per attachment: enable | factors | ops, and its write mask
} vkr_pipe_key;
VkPipeline vkr_pipe_get(const vkr_pipe_key *k, vkr_prog *p);

// ---------- submissions (vkr_submit.c) ----------
typedef struct vkr_sub vkr_sub;
VkCommandBuffer vkr_cb(void);                     // the open submission's command buffer (a submission opens one when none is open)
VkDescriptorSet vkr_desc_alloc(VkDescriptorSetLayout l);   // from the open submission's descriptor pools (freed when it completes)
int vkr_scratch(VkDeviceSize n, VkDeviceSize align, VkBuffer *buf, VkDeviceSize *off, void **map);   // host-visible bytes that live until the submission completes
void vkr_sub_post_event(volatile uint32_t *val, uint32_t mode, uint32_t v);
void vkr_sub_post_counter(uint64_t addr, uint64_t value, int timestamp_only);
void vkr_sub_post_sync(sync_t *s);
void vkr_sub_hold_tex(vkr_tex *x);               // keep the texture until this submission completes
void vkr_defer_destroy_buffer(VkBuffer b, VkDeviceMemory m);   // after every submission made so far completes
uint64_t vkr_fence_next(void);                    // the fence the open submission will commit with
uint64_t vkr_completed(void);
void vkr_wait_fence(uint64_t f);
void vkr_test_gate(uint64_t value);               // tests: submissions committed from now on wait until the test opens the gate to at least value (vkr_test_gate_open); 0 = none
void vkr_test_gate_open(uint64_t value);

// ---------- replay (vkr_exec.c) ----------
void vkr_exec_end_pass(void);                     // close the open render pass (before a transfer, a barrier, a submission's end)
void vkr_exec_sub_begin(void);
void vkr_exec_sub_end(void);
void vkr_test_depth_clip_control(int on);   // tests: 0 = take the specialization-constant path for NVN's GL depth even where the device has depth clip control
// The op table: what the Vulkan replay does with each record (vkr_coverage.py reads it)
enum { VKR_OP_DONE, VKR_OP_PARTIAL, VKR_OP_TODO, VKR_OP_QUEUE };   // QUEUE: the queue (nvn_queue.inc) handles it before replay, mtl_exec does not see it from a queue
extern const uint8_t vkr_op_status[OP_COUNT_];

// ---------- barriers ----------
void vkr_barrier_all(VkCommandBuffer cb);         // every earlier command's memory writes visible to every later command (the conservative barrier of this first version)
void vkr_image_barrier(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to);

// ---------- images written out (vkr_shot.c) ----------
int vkr_write_png(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h, size_t row);
int vkr_write_ppm(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h, size_t row);
