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
    X(vkCmdCopyImage) X(vkCmdFillBuffer) X(vkCmdUpdateBuffer) X(vkCmdDrawIndirect) X(vkCmdDrawIndexedIndirect) X(vkCmdBlitImage) X(vkCmdResolveImage) \
    X(vkCreatePipelineCache) X(vkDestroyPipelineCache) X(vkGetPipelineCacheData) \
    X(vkCmdDrawIndirectCount) X(vkCmdDrawIndexedIndirectCount) X(vkCreateComputePipelines) X(vkCmdDispatch) X(vkCmdDispatchIndirect) X(vkCreateQueryPool) X(vkDestroyQueryPool) X(vkCmdResetQueryPool) X(vkResetQueryPool) X(vkCmdBeginQuery) X(vkCmdEndQuery) X(vkGetQueryPoolResults) \
    X(vkCmdPushConstants) X(vkCreateBufferView) X(vkDestroyBufferView)
#define VKR_OPTIONAL_DEVICE_FNS(X) X(vkGetMemoryHostPointerPropertiesEXT) \
    X(vkCmdBindTransformFeedbackBuffersEXT) X(vkCmdBeginTransformFeedbackEXT) X(vkCmdEndTransformFeedbackEXT) X(vkCmdDrawIndirectByteCountEXT) \
    X(vkCmdBeginQueryIndexedEXT) X(vkCmdEndQueryIndexedEXT) \
    X(vkCreateSwapchainKHR) X(vkDestroySwapchainKHR) X(vkGetSwapchainImagesKHR) X(vkAcquireNextImageKHR) X(vkQueuePresentKHR)
// VK_KHR_surface and the platform's surface extension (loaded when the instance has them; vkr_present.c)
#define VKR_OPTIONAL_INSTANCE_FNS(X) X(vkDestroySurfaceKHR) X(vkGetPhysicalDeviceSurfaceSupportKHR) X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) \
    X(vkGetPhysicalDeviceSurfaceFormatsKHR) X(vkGetPhysicalDeviceSurfacePresentModesKHR) X(vkCreateHeadlessSurfaceEXT)
#define VKR_DECL(f) extern PFN_##f f;
VKR_GLOBAL_FNS(VKR_DECL) VKR_INSTANCE_FNS(VKR_DECL) VKR_DEVICE_FNS(VKR_DECL) VKR_OPTIONAL_DEVICE_FNS(VKR_DECL) VKR_OPTIONAL_INSTANCE_FNS(VKR_DECL)
#undef VKR_DECL

// ---------- the device (vkr_device.c) ----------
typedef struct {
    VkInstance inst; VkPhysicalDevice phys; VkDevice dev; VkQueue queue; uint32_t qfam;
    VkPhysicalDeviceProperties props; VkPhysicalDeviceMemoryProperties mem;
    // what the device offers of what the layer asks for (the table vkr_features in vkr_device.c; each is enabled when offered)
    int emh, dcc, u8, cbc, logic_op, dual_src, independent_blend, depth_clamp, fill_non_solid, depth_bounds, aniso, bc, astc, wide_lines, depth_bias_clamp, mirror_clamp, minmax, cbc_nofmt; uint32_t cbc_max, stat_bits;
    VkDeviceSize import_align;   // minImportedHostPointerAlignment (VK_EXT_external_memory_host), 0 without the extension
    int surface, headless, android, swapchain;   // instance: VK_KHR_surface, VK_EXT_headless_surface, VK_KHR_android_surface; device: VK_KHR_swapchain
    int draw_indirect_count, multi_draw_indirect, draw_indirect_first_instance, occlusion_precise, host_query_reset, pipeline_stats, geometry, frag_stores, vtx_stores, img_rw_nofmt;   // features (vkr_features)
    int tess, xfb, xfb_query, xfb_draw, multi_viewport, bc_off;   // tessellationShader; VK_EXT_transform_feedback (its queries, its byte-count draws); multiViewport; bc_off: BC decoded on the CPU (no BC, or DM_VK_BC=cpu)
    void *(*gipa)(VkInstance, const char *);     // vkGetInstanceProcAddr, for the platform's surface entry point (vkr_present.c)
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
                     VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT | \
                     (g_vk.xfb ? VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT | VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_COUNTER_BUFFER_BIT_EXT : 0))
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
VkBufferView vkr_tex_buffer_view(const tex_t *t, int storage);   // a buffer texture's (NVN_TEXTURE_TARGET_BUFFER) texel buffer view over its storage (cached); VK_NULL_HANDLE with a red line
int vkr_sampler_linear(int slot);               // the sampler registered at that slot magnifies linearly
// BC1-5 and BC7 decoded on the CPU (vkr_bc.c), for a device without textureCompressionBC: one 4x4 block to 16 RGBA texels (8 bits a channel; BC4 / BC5 signed as SNORM bytes)
int vkr_bc_decode(int nvn_format, const uint8_t *block, uint8_t out[64]);   // 0 = not a format decoded here
VkFormat vkr_bc_target(int nvn_format);          // the uncompressed format a decoded BC texture is made in; UNDEFINED = not decoded

// ---------- shaders and programs (vkr_shader.c) ----------
enum { VKR_STAGES = 6, VKR_CS = 5 };              // vertex, fragment, geometry, tessellation control, tessellation evaluation, compute (NVN stage order); a program is graphics or compute
enum { VKR_BIND_NONE, VKR_BIND_CBUF, VKR_BIND_C1, VKR_BIND_DRVCB, VKR_BIND_SUPPORT, VKR_BIND_TEX, VKR_BIND_SAMP_TEX, VKR_BIND_SAMP, VKR_BIND_SBUF, VKR_BIND_IMG,
       VKR_BIND_TBUF, VKR_BIND_TBIAS, VKR_BIND_SBUF_PUSH, VKR_BIND_OTHER };
// view_type: the image view type its declaration needs (-1 = not an image). samp: a combined texture's sampler, -1 = from the texture slot's own handle (NVN's combined handle),
// else the separate sampler slot it comes from (handle type 2: a separate texture with a separate sampler). rw: a storage buffer or image the shader writes
typedef struct { int kind, reg, set, binding, count, view_type, samp, rw, off; VkDescriptorType type; char kind_name[16]; } vkr_binding;   // off: sbuf_push's byte in c[24]
typedef struct {
    int stage; char key[17]; VkShaderModule mod; VkShaderStageFlagBits vk_stage;
    vkr_binding *b; int nb;
    uint32_t vin_mask;                            // vertex shader: input locations it reads
    int depth_spec;                               // the module has the DMSH_VK_SPEC_DEPTH_GL specialization constant
    int alpha_spec, push_size;                    // pixel shader: the DMSH_VK_SPEC_ALPHA_FUNC constant and the push constant block of its reference (bytes, 0 = none)
    struct { uint32_t stride; } tf[4]; int tf_any; // transform feedback: each buffer's stride as the module captures it (the reflection's "tf"; 0 = not captured)
    int tess_mode[4];                             // hull / domain: the control section's declared mode, spacing, point mode, winding (-1 = not declared; the reflection's "tess_mode")
    uint32_t *spv; size_t nspv;                    // a domain shader's words, kept for its per-program execution modes (vkr_prog_get)
    vkr_buffer c1; int has_c1;
} vkr_shader;
typedef struct {
    uint64_t serial; int ok; vkr_shader *sh[VKR_STAGES];
    VkDescriptorSetLayout set_layout[VKR_STAGES]; VkPipelineLayout layout;
    VkPipeline cpipe; int cpipe_tried;            // a compute program's pipeline (vkr_pipe_compute)
    VkShaderModule ds_mod;                        // tessellation: the domain shader with the program's resolved execution modes (domain > hull > default)
    int tess_cw, tess_point, tess_spacing, tess_domain;   // the resolved fields (VK names: SPIR-V execution modes)
    int tf_any; uint32_t tf_stride[4];            // the last stage before the rasterizer captures transform feedback: its buffers' strides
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
    uint8_t alpha_func, patch_cp, pad_[2];        // the alpha test's function (NVN_ALPHA_FUNC, 8 always: DMSH_VK_SPEC_ALPHA_FUNC); control points of a patch (tessellation)
    uint32_t blend[8][2];                         // per attachment: enable | factors | ops, and its write mask
} vkr_pipe_key;
VkPipeline vkr_pipe_get(const vkr_pipe_key *k, vkr_prog *p);
VkPipeline vkr_pipe_compute(vkr_prog *p);        // a compute program's one pipeline; VK_NULL_HANDLE when it failed (one red line)

// ---------- submissions (vkr_submit.c) ----------
typedef struct vkr_sub vkr_sub;
VkCommandBuffer vkr_cb(void);                     // the open submission's command buffer (a submission opens one when none is open)
VkDescriptorSet vkr_desc_alloc(VkDescriptorSetLayout l);   // from the open submission's descriptor pools (freed when it completes)
int vkr_scratch(VkDeviceSize n, VkDeviceSize align, VkBuffer *buf, VkDeviceSize *off, void **map);   // host-visible bytes that live until the submission completes
void vkr_sub_post_event(volatile uint32_t *val, uint32_t mode, uint32_t v);
void vkr_sub_post_counter(uint64_t addr, uint64_t value, int timestamp_only);
void vkr_sub_post_sync(sync_t *s);
// occlusion queries (NVN_COUNTER_TYPE_SAMPLES_PASSED): a query of the open submission's pool (0 = none left); at completion, in record order, a segment's result is added to
// the queue's running count, a reset zeroes it, a report writes {count, timestamp}
// Each NVN queue has its own counters (vkr_exec.c qstate: a block the completion thread writes, freed by vkr_defer_free after the submissions in flight): VKR_C_SAMPLES samples passed,
// VKR_C_TF_WRITTEN the primitives transform feedback wrote (a VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT query's first result)
// VKR_C_PRIM_GEN the primitives generated (the statistics query's clipping invocations: the primitives the last stage before the rasterizer emitted), VKR_C_STAT0 + i the pipeline
// statistic of NVN counter type 2 + i (INPUT_VERTICES ... CLIPPER_OUTPUT_PRIMITIVES), from a pipeline statistics query (g_vk.stat_bits: the statistics a query of the pool has)
enum { VKR_C_SAMPLES, VKR_C_TF_WRITTEN, VKR_C_PRIM_GEN, VKR_C_STAT0, VKR_NSTATS = 11, VKR_NCOUNTERS = VKR_C_STAT0 + VKR_NSTATS };
enum { VKR_QP_OCC, VKR_QP_XFB, VKR_QP_STAT, VKR_NQP };   // the query pools of a submission
extern const uint32_t vkr_stat_bit[VKR_NSTATS];   // NVN counter type 2 + i: its VkQueryPipelineStatisticFlagBits (0: none)
int vkr_sub_query(int pool_kind, VkQueryPool *pool, uint32_t *idx);
enum { VKR_Q_SEGMENT = 3, VKR_Q_ZERO, VKR_Q_REPORT };
void vkr_sub_post_query(int kind, uint64_t *counters, int which, VkQueryPool pool, uint32_t idx, uint64_t addr);
void vkr_sub_hold_tex(vkr_tex *x);               // keep the texture until this submission completes
void vkr_defer_destroy_buffer(VkBuffer b, VkDeviceMemory m);   // after every submission made so far completes
void vkr_defer_free(void *p);                                  // free(p) after every submission made so far completes (opens none: any thread)
uint64_t vkr_fence_next(void);                    // the fence the open submission will commit with
uint64_t vkr_completed(void);
void vkr_wait_fence(uint64_t f);
void vkr_queue_idle(void);                        // every submission and present queued so far has finished (vkQueueWaitIdle under the queue lock)
void vkr_test_gate(uint64_t value);               // tests: submissions committed from now on wait until the test opens the gate to at least value (vkr_test_gate_open); 0 = none
void vkr_test_gate_open(uint64_t value);

// ---------- presentation (vkr_present.c; the front end's calls are vkr_front.h) ----------
typedef struct {
    int surface, acquired, readback;              // surface: a surface is set; readback: the image can be copied from (TRANSFER_SRC)
    uint32_t index, acq_slot, w, h; VkFormat fmt;
    VkSemaphore wait, signal; VkImage image;
} vkr_swap_frame;
int vkr_swap_acquire(vkr_swap_frame *f, VkFormat src_fmt, double period_s);   // 1 = an image (the present lock held until vkr_swap_present)
void vkr_swap_record(VkCommandBuffer cb, const vkr_swap_frame *f, vkr_tex *x, const int crop[4], int flip, int to_src);
void vkr_swap_finish_layout(VkCommandBuffer cb, const vkr_swap_frame *f);
void vkr_swap_present(vkr_swap_frame *f, uint64_t fence, pthread_mutex_t *queue_mu);
int vkr_present_has_surface(void);
int vkr_present_wants_readback(void);
int vkr_present_crop(uint32_t tw, uint32_t th, const int crop[4], int32_t r[4]);
void vkr_present_shape_note(uint32_t tw, uint32_t th, const int crop[4]);   // the picture's shape to the front end (front_picture_shape) when it changes
void front_picture_shape(int w, int h);   // the host's front end (front.h; front_linux.c, the Android app's front_android.c)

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
void vkr_barrier_from(VkCommandBuffer cb, VkPipelineStageFlags2 src, VkAccessFlags2 src_access);   // the writes of those stages visible to every later command
void vkr_image_barrier(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to);

// ---------- images written out (vkr_shot.c) ----------
int vkr_write_png(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h, size_t row);
int vkr_write_ppm(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h, size_t row);

// ---------- what the host calls outside the replay interface headers (nvn_mtl.m defines these on Apple platforms; the Linux host links them from here) ----------
void mtl_present_progress(uint64_t *queued, uint64_t *done);   // hle_vi.c ListFrameHistory: the last present ticket made, and the last one handed on (vkr_submit.c)
int mtl_pso_prebuild_tool(void);                              // main.c: DM_PSO_PREBUILD=tool / export, the Metal pipeline prebuild; 0 = not a tool run (vkr_stubs.c)
// DM_CTL commands (hle_hid.c)
void dm_gfx_shot_at(long k, const char *path);                // "shot": the picture of the k-th present from now, PNG (PPM for a .ppm path) (vkr_submit.c)
void dm_gfx_texlist(int target);                              // "texlist": the registered textures of that NVN target, one line each (vkr_tex.c)
void dm_gfx_texraw(uint64_t serial, const char *path);        // the Metal backend's diagnostics, not on Vulkan yet: a red line each (vkr_stubs.c)
void dm_gfx_texdump_next(const char *path);
void dm_gfx_passdump_next(long n);
void dm_gfx_bufsnap(const char *key, uint64_t a, size_t n, const char *path);
void dm_gfx_restop(void);
void dm_gfx_memtrim(void);
