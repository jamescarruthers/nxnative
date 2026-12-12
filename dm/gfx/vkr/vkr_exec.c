// The replay of NVN command records (nvn_obj.h) on Vulkan: mtl_exec walks a recording's records into the open submission's command buffer, as nvn_mtl.m does on Metal.
// State: NVN state belongs to the queue and lives on across command buffers and submissions, so each queue (mtl_queue_activate) has its own copy of every bind and state object
// (qstate). Render passes: Vulkan 1.3 dynamic rendering. A pass begins at the first draw or clear after SET_RT and ends before anything that may not run inside one (a copy, a barrier,
// a texture upload or layout change, the submission's end). A clear of the whole target (scissor and channel mask included) waiting for its pass becomes the pass's load operation,
// as tile GPUs want it; any other clear is vkCmdClearAttachments inside the pass.
// Ordering (this first version is conservative): every pass end and every transfer sets need_barrier, and the next GPU operation begins with a full memory barrier
// (vkr_barrier_all); each submission begins with one too (earlier submissions' writes) and ends with one for the host (counters, the copy backing's downloads).
// Window origin (docs/reference/rendering.md, "Lower-left window origin"): with NVN's lower-left origin the picture is stored bottom row first, as on Metal: viewports keep a positive
// height, the winding is mirrored, and the present flips the rows; with the upper-left origin a viewport takes a negative height (y + h, -h) and the winding is kept.
#include "vkr.h"
#include "../nvn/dmsh_abi.h"
#include "../nvn/dmsh_vk_abi.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>

int nvn_dpool_base(const void *pool, int tex);

// ---------- the op table (VULKAN.md is made from it by vkr_coverage.py) ----------
const uint8_t vkr_op_status[OP_COUNT_] = {
    [OP_END] = VKR_OP_DONE, [OP_JUMP] = VKR_OP_DONE, [OP_BEGIN] = VKR_OP_DONE, [OP_CALL] = VKR_OP_DONE,
    [OP_SIGNAL_EVENT] = VKR_OP_DONE, [OP_REPORT_COUNTER] = VKR_OP_PARTIAL, [OP_COPY_B2B] = VKR_OP_DONE, [OP_UPDATE_UB] = VKR_OP_DONE,
    [OP_SET_RT] = VKR_OP_PARTIAL, [OP_CLEAR_COLOR] = VKR_OP_PARTIAL, [OP_CLEAR_DS] = VKR_OP_PARTIAL, [OP_VIEWPORTS] = VKR_OP_PARTIAL, [OP_SCISSOR] = VKR_OP_DONE,
    [OP_DEPTH_RANGE] = VKR_OP_PARTIAL, [OP_BIND_PROGRAM] = VKR_OP_PARTIAL, [OP_BIND_STATE] = VKR_OP_PARTIAL, [OP_BIND_VATTR] = VKR_OP_DONE, [OP_BIND_VSTREAM] = VKR_OP_PARTIAL,
    [OP_BIND_VBUF] = VKR_OP_DONE, [OP_BIND_UBO] = VKR_OP_DONE, [OP_BIND_SSBO] = VKR_OP_DONE, [OP_BIND_TEX] = VKR_OP_PARTIAL, [OP_BIND_SAMP] = VKR_OP_DONE,
    [OP_STENCIL] = VKR_OP_DONE, [OP_POLY_OFFSET] = VKR_OP_DONE, [OP_DRAW] = VKR_OP_PARTIAL, [OP_DRAW_IDX] = VKR_OP_PARTIAL, [OP_DISPATCH] = VKR_OP_DONE,
    [OP_BARRIER] = VKR_OP_DONE, [OP_SET_TEX_POOL] = VKR_OP_DONE, [OP_SET_SAMP_POOL] = VKR_OP_DONE, [OP_COPY_B2T] = VKR_OP_PARTIAL, [OP_COPY_STRIDE] = VKR_OP_DONE,
    [OP_BLEND_COLOR] = VKR_OP_DONE, [OP_COPY_T2B] = VKR_OP_PARTIAL, [OP_BIND_IMG] = VKR_OP_PARTIAL, [OP_COPY_T2T] = VKR_OP_PARTIAL, [OP_RESET_COUNTER] = VKR_OP_PARTIAL,
    [OP_CLEAR_TEX] = VKR_OP_PARTIAL, [OP_CLEAR_BUF] = VKR_OP_DONE, [OP_DEPTH_CLAMP] = VKR_OP_DONE, [OP_RENDER_COND] = VKR_OP_DONE, [OP_FENCE_SYNC] = VKR_OP_DONE,
    [OP_TF_BIND] = VKR_OP_DONE, [OP_TF_STATE] = VKR_OP_DONE, [OP_RAST_DISCARD] = VKR_OP_DONE, [OP_VP_SWIZZLE] = VKR_OP_PARTIAL, [OP_BIND_TEX1] = VKR_OP_PARTIAL,
    [OP_PRIM_RESTART] = VKR_OP_PARTIAL, [OP_BIND_UBO_SMALL] = VKR_OP_DONE, [OP_BIND_VBUF1] = VKR_OP_DONE, [OP_DRAW_TEX] = VKR_OP_PARTIAL, [OP_ALPHA_REF] = VKR_OP_DONE,
    [OP_PUSH_CONST] = VKR_OP_DONE, [OP_DLSS] = VKR_OP_TODO, [OP_MULTI_DRAW] = VKR_OP_DONE, [OP_WAIT_EVENT] = VKR_OP_QUEUE, [OP_WAIT_SYNC] = VKR_OP_QUEUE,
    [OP_PATCH_SIZE] = VKR_OP_DONE, [OP_LINE_WIDTH] = VKR_OP_PARTIAL, [OP_AS_BUILD] = VKR_OP_TODO, [OP_AS_COPY] = VKR_OP_TODO, [OP_BIND_AS] = VKR_OP_TODO,
    [OP_RT_DISPATCH] = VKR_OP_TODO, [OP_DEPTH_BOUNDS] = VKR_OP_PARTIAL, [OP_REPORT_VALUE] = VKR_OP_DONE,
};

// ---------- a queue's state ----------
typedef struct { uint64_t addr, size; } range_t;
enum { TEX_SLOTS = 256, SAMP_SLOTS = 128, UBO_SLOTS = 18, SSBO_SLOTS = 16, IMG_SLOTS = 32, NSTAGE = 6 };
typedef struct qstate {
    uint64_t serial; struct qstate *next;
    int q_origin_ll;                                            // the queue's origin (mtl_set_queue_origin_lower_left), for viewports recorded without one
    // render targets: copies of the record's texture snapshots (the record's memory goes after replay, not at completion)
    int rt_n; tex_t col[8]; view_t cview[8]; uint8_t has_col[8], has_cview[8];
    tex_t dep; view_t dview; uint8_t has_dep, has_dview;
    const prog_t *prog, *cprog;                                 // graphics and compute programs: the host's immutable copies (own_prog_record), which live on by serial
    blend_st blend[8]; color_st color; chmask_st chmask; ms_st ms; poly_st poly; ds_st ds;
    uint32_t vattr[16]; vs_st vstream[16]; range_t vbuf[16];
    range_t ubo[NSTAGE][UBO_SLOTS], ssbo[NSTAGE][SSBO_SLOTS];
    uint64_t tex[NSTAGE][TEX_SLOTS], samp[NSTAGE][SAMP_SLOTS], img[NSTAGE][IMG_SLOTS];
    int tex_base, samp_base;
    float vp[16][4]; int nvp; int origin_ll; float dr[2];   // the viewports set (nvp: one past the highest set; the first: vp[0])
    p_scissor sc;
    uint32_t st_cmp[2], st_wm[2], st_ref[2];                    // front, back
    p_poly_offset po; float blend_color[4]; p_prim_restart restart; int rast_discard; float line_width; p_depth_bounds dbnd; int depth_clamp;
    int rc_skip;                                                // a render-enable block evaluated false is active: draws and clears are dropped
    uint64_t *ctr; int ctr_on[VKR_NCOUNTERS];                   // the queue's counters (vkr.h VKR_C_*; written by the completion thread) and whether counting has begun
    float alpha_ref;                                            // SetAlphaRef
    uint8_t push[2][DMSH_PUSH_BLOCKS * DMSH_PUSH_SIZE];         // NVN2 push constants: the graphics and the compute group's c[24] (p_push_const)
    int patch_n;                                                // SetPatchSize: control points of a patch
    uint8_t vp_sw[16][4];                                       // each viewport's swizzle, XOR the identity (p_vp_swizzle)
    range_t tf_buf[4]; uint64_t tf_ctl; int tf_on, tf_fresh;    // transform feedback: the bound buffers, the game's control buffer, capturing (begun and not paused), begun and not drawn yet
    uint64_t tf_last_ctl; uint32_t tf_last_stride;              // the last capture's control buffer and its buffer 0 stride (DrawTransformFeedback)
} qstate;
static qstate *g_queues, *S;
static int g_dev_origin_ll = 1, g_depth_zero;
static int g_dcc_use = 1;   // tests turn it off to run the specialization-constant path on a device with depth clip control
void vkr_test_depth_clip_control(int on) { g_dcc_use = on != 0; }

static void state_reset(qstate *q) {
    uint64_t serial = q->serial; qstate *next = q->next; int qo = q->q_origin_ll; uint64_t *ctr = q->ctr;
    memset(q, 0, sizeof *q);
    q->serial = serial; q->next = next; q->q_origin_ll = qo; q->origin_ll = qo; q->ctr = ctr; q->patch_n = 1;
    for (int i = 0; i < 8; i++) { q->blend[i].target = (uint64_t)i; q->blend[i].src_rgb = q->blend[i].src_a = 2; q->blend[i].dst_rgb = q->blend[i].dst_a = 1; q->blend[i].eq_rgb = q->blend[i].eq_a = 1; }
    q->color.logic_op = 3; q->color.alpha_func = 8;
    q->chmask.mask = 0xffffffffu;
    q->poly.cull = 0; q->poly.front = 1; q->poly.mode = 2;
    q->ds.dt = 0; q->ds.dw = 1; q->ds.df = 2; q->ds.sf_f = q->ds.sf_b = 8;
    q->ds.fail_f = q->ds.zfail_f = q->ds.zpass_f = q->ds.fail_b = q->ds.zfail_b = q->ds.zpass_b = 1;
    q->ms.samples = 0;
    for (int f = 0; f < 2; f++) { q->st_cmp[f] = 0xff; q->st_wm[f] = 0xff; q->st_ref[f] = 0; }
    q->dr[0] = 0.f; q->dr[1] = 1.f; q->line_width = 1.f;
    q->sc = (p_scissor){0, 0, 0x7fff0000, 0x7fff0000};
    q->vp[0][2] = q->vp[0][3] = 0.f; q->nvp = 1;
}
static qstate *queue_state(uint64_t serial) {
    for (qstate *q = g_queues; q; q = q->next) if (q->serial == serial) return q;
    qstate *q = calloc(1, sizeof *q);
    q->serial = serial; q->q_origin_ll = g_dev_origin_ll; q->next = g_queues; g_queues = q;
    q->ctr = calloc(VKR_NCOUNTERS, sizeof *q->ctr);
    state_reset(q);
    return q;
}
static qstate *cur(void) { if (!S) S = queue_state(0); return S; }

// ---------- the open command buffer's replay state ----------
enum { D_VP = 1, D_SC = 2, D_RAST = 4, D_DS = 8, D_BLENDC = 16, D_BIAS = 32, D_DBND = 64, D_ALL = 127 };
typedef struct { VkDescriptorType type; VkBuffer buf; VkDeviceSize off, range; VkImageView view; VkSampler samp; VkImageLayout layout; VkBufferView bv; } dslot;   // layout 0: SHADER_READ_ONLY_OPTIMAL; bv: a texel buffer
static struct {
    int open;                                                   // a render pass is open
    uint32_t w, h;                                              // its render area (also the target size a pending clear is checked against)
    int need_barrier;
    uint8_t clr_c[8]; VkClearColorValue clr_v[8]; int clr_d, clr_s; float clr_depth; uint32_t clr_stencil;   // clears waiting to be the next pass's load operations
    VkPipeline pipe; uint32_t dirty;
    VkDescriptorSetLayout set_layout[VKR_STAGES]; VkDescriptorSet set[VKR_STAGES]; dslot *last[VKR_STAGES]; int nlast[VKR_STAGES];
    VkBuffer sup_buf; VkDeviceSize sup_off; float sup_w, sup_h;   // the support buffer block of this submission
    VkPipeline cpipe;                                             // the compute pipeline bound
    int q_active[VKR_NQP]; VkQueryPool q_pool[VKR_NQP]; uint32_t q_idx[VKR_NQP];   // the queries counting this pass's draws (VKR_QP_*: ended with the pass, or at a counter reset or report)
    int xfb_active, xfb_n; uint64_t xfb_ctl; VkBool32 xfb_used[4];// a transform feedback capture is active in this pass (one pipeline: any change ends the pass) and its control buffer
    int push_ok[2]; VkBuffer push_buf[2]; VkDeviceSize push_off[2];   // the push constant blocks of this submission as the queue's state has them (cleared by OP_PUSH_CONST)
} R;
static vkr_buffer g_zero;                                       // 64 KiB of zeros: unbound uniform buffers, the driver bank, missing vertex streams
static VkImage g_dummy_img; static VkDeviceMemory g_dummy_mem; static VkImageView g_dummy_view[8]; static int g_dummy_ready;

static int zero_ready(void) {
    if (g_zero.buf) return 1;
    if (!vkr_buffer_make(&g_zero, 65536, VKR_BUF_ALL, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) return 0;
    memset(g_zero.map, 0, 65536);
    return 1;
}
// A 1x1 black image with 6 layers (cube compatible) for texture bindings with nothing behind them: one view per view type a shader may declare
static VkImageView dummy_view(VkCommandBuffer cb, int vt) {
    if (!g_dummy_img) {
        VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, {1, 1, 1}, 1, 6,
                                VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
        if (vkCreateImage(g_vk.dev, &ci, NULL, &g_dummy_img)) return VK_NULL_HANDLE;
        VkMemoryRequirements mr; vkGetImageMemoryRequirements(g_vk.dev, g_dummy_img, &mr);
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, vkr_mem_type(mr.memoryTypeBits, 0)};
        vkAllocateMemory(g_vk.dev, &ai, NULL, &g_dummy_mem); vkBindImageMemory(g_vk.dev, g_dummy_img, g_dummy_mem, 0);
    }
    if (!g_dummy_ready && cb) {   // cleared once, outside a pass
        VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 6};
        vkr_image_barrier(cb, g_dummy_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkClearColorValue black = {{0, 0, 0, 0}};
        vkCmdClearColorImage(cb, g_dummy_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &all);
        vkr_image_barrier(cb, g_dummy_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        g_dummy_ready = 1;
    }
    if (vt < 0 || vt > 7 || vt == VK_IMAGE_VIEW_TYPE_3D || vt == VK_IMAGE_VIEW_TYPE_1D || vt == VK_IMAGE_VIEW_TYPE_1D_ARRAY) {
        VKR_RED_ONCE("an unbound texture of view type %d has no stand-in image (2D, 2D array and cube ones only)", vt); return VK_NULL_HANDLE;
    }
    if (!g_dummy_view[vt]) {
        uint32_t layers = vt == VK_IMAGE_VIEW_TYPE_CUBE || vt == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY ? 6 : 1;
        VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, g_dummy_img, (VkImageViewType)vt, VK_FORMAT_R8G8B8A8_UNORM, {0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers}};
        vkCreateImageView(g_vk.dev, &vi, NULL, &g_dummy_view[vt]);
    }
    return g_dummy_view[vt];
}

// ---------- barriers ----------
// need_barrier: 1 any earlier command may have written (a pass, a transfer: the full barrier); 2 only compute shaders wrote since the last barrier (a dispatch: its shader writes)
static void barrier_if_needed(VkCommandBuffer cb) {
    if (R.need_barrier == 2) vkr_barrier_from(cb, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
    else if (R.need_barrier) vkr_barrier_all(cb);
    R.need_barrier = 0;
}
static void barrier_host(VkCommandBuffer cb) {
    VkMemoryBarrier2 m = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, NULL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT};
    VkDependencyInfo d = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, NULL, 0, 1, &m, 0, NULL, 0, NULL};
    vkCmdPipelineBarrier2(cb, &d);
}

// ---------- formats ----------
static int fmt_int(VkFormat f) {   // 1 unsigned integer, 2 signed integer, 0 otherwise
    switch (f) {
        case VK_FORMAT_R8_UINT: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R16_UINT: case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16B16A16_UINT:
        case VK_FORMAT_R32_UINT: case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_A2B10G10R10_UINT_PACK32: case VK_FORMAT_B8G8R8A8_UINT: case VK_FORMAT_R64_UINT:
            return 1;
        case VK_FORMAT_R8_SINT: case VK_FORMAT_R8G8_SINT: case VK_FORMAT_R8G8B8A8_SINT: case VK_FORMAT_R16_SINT: case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16B16A16_SINT:
        case VK_FORMAT_R32_SINT: case VK_FORMAT_R32G32_SINT: case VK_FORMAT_R32G32B32A32_SINT: case VK_FORMAT_B8G8R8A8_SINT:
            return 2;
        default: return 0;
    }
}
static VkClearColorValue clear_value(VkFormat f, const float rgba[4]) {
    VkClearColorValue v; int k = fmt_int(f);
    for (int i = 0; i < 4; i++) {
        if (k == 1) v.uint32[i] = rgba[i] <= 0.f ? 0u : rgba[i] >= 4294967295.f ? 0xffffffffu : (uint32_t)rgba[i];
        else if (k == 2) v.int32[i] = (int32_t)rgba[i];
        else v.float32[i] = rgba[i];
    }
    return v;
}

// ---------- render targets and passes ----------
static uint32_t lvl(uint32_t v, uint32_t l) { v >>= l; return v ? v : 1; }
static uint32_t view_level(const view_t *v, uint8_t has) { return has && v->set_levels ? v->base_level : 0; }
// The targets' common size (the smallest of each dimension); 0 with no target
static int rt_size(uint32_t *w, uint32_t *h) {
    qstate *q = cur(); uint32_t W = UINT32_MAX, H = UINT32_MAX;
    for (int i = 0; i < q->rt_n; i++) if (q->has_col[i]) { uint32_t l = view_level(&q->cview[i], q->has_cview[i]); W = lvl(q->col[i].d.width, l) < W ? lvl(q->col[i].d.width, l) : W; H = lvl(q->col[i].d.height, l) < H ? lvl(q->col[i].d.height, l) : H; }
    if (q->has_dep) { uint32_t l = view_level(&q->dview, q->has_dview); W = lvl(q->dep.d.width, l) < W ? lvl(q->dep.d.width, l) : W; H = lvl(q->dep.d.height, l) < H ? lvl(q->dep.d.height, l) : H; }
    if (W == UINT32_MAX) return 0;
    *w = W; *h = H; return 1;
}
static int pending_clears(void) { int p = R.clr_d || R.clr_s; for (int i = 0; i < 8; i++) p |= R.clr_c[i]; return p; }
// ---------- occlusion queries (NVN_COUNTER_TYPE_SAMPLES_PASSED) ----------
// NVN: samples passed is one counter on the queue; ResetCounter zeroes it, every draw after adds the samples that passed, ReportCounter writes {count, timestamp} when the GPU
// gets there. Here each run of draws inside one pass is a Vulkan occlusion query (a segment); a segment ends at the end of its pass, at a reset and at a report, and the
// completion thread adds each segment's result to the count in record order (vkr_submit.c run_post). Counting starts at the first reset or, for a game that never resets, at
// the first report (the GPU's counter runs from the queue's creation, so such a game reads the difference of two reports): as nvn_mtl.m does
// TF_PRIMITIVES_WRITTEN is the same with a transform feedback stream query (stream 0, whose first result is the primitives written); the pipeline statistics (INPUT_VERTICES ...
// CLIPPER_OUTPUT_PRIMITIVES) and PRIMITIVES_GENERATED (the clipper's invocations: what the last stage before the rasterizer emitted; VK_EXT_primitives_generated_query would also
// count under rasterizer discard, but phones are not probed for it) with one pipeline statistics query for all of them. Nothing in NVN's set is counted outside a pass (they count
// draws). Each NVN queue has its own counters (qstate ctr)
const uint32_t vkr_stat_bit[VKR_NSTATS] = {
    VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_VERTICES_BIT, VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_PRIMITIVES_BIT, VK_QUERY_PIPELINE_STATISTIC_VERTEX_SHADER_INVOCATIONS_BIT,
    VK_QUERY_PIPELINE_STATISTIC_TESSELLATION_CONTROL_SHADER_PATCHES_BIT,   // NVN counts hull invocations (one per output control point): Vulkan counts patches
    VK_QUERY_PIPELINE_STATISTIC_TESSELLATION_EVALUATION_SHADER_INVOCATIONS_BIT, VK_QUERY_PIPELINE_STATISTIC_GEOMETRY_SHADER_INVOCATIONS_BIT,
    VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT,
    0,   // TESS_EVALUATION_SHADER_PRIMITIVES: no Vulkan statistic
    VK_QUERY_PIPELINE_STATISTIC_GEOMETRY_SHADER_PRIMITIVES_BIT, VK_QUERY_PIPELINE_STATISTIC_CLIPPING_INVOCATIONS_BIT, VK_QUERY_PIPELINE_STATISTIC_CLIPPING_PRIMITIVES_BIT};
static int qp_of(int c) { return c == VKR_C_SAMPLES ? VKR_QP_OCC : c == VKR_C_TF_WRITTEN ? VKR_QP_XFB : VKR_QP_STAT; }
static void seg_end(int k) {
    if (!R.q_active[k]) return;
    if (k == VKR_QP_XFB) vkCmdEndQueryIndexedEXT(vkr_cb(), R.q_pool[k], R.q_idx[k], 0); else vkCmdEndQuery(vkr_cb(), R.q_pool[k], R.q_idx[k]);
    vkr_sub_post_query(VKR_Q_SEGMENT, cur()->ctr, k == VKR_QP_XFB ? VKR_C_TF_WRITTEN : k == VKR_QP_STAT ? VKR_C_STAT0 : VKR_C_SAMPLES, R.q_pool[k], R.q_idx[k], 0);
    R.q_active[k] = 0;
}
static void occ_end(void) { seg_end(VKR_QP_OCC); seg_end(VKR_QP_XFB); seg_end(VKR_QP_STAT); }
static void occ_begin(VkCommandBuffer cb) {   // before a draw, inside its pass
    qstate *q = cur();
    if (q->ctr_on[VKR_C_SAMPLES] && !R.q_active[VKR_QP_OCC] && vkr_sub_query(VKR_QP_OCC, &R.q_pool[VKR_QP_OCC], &R.q_idx[VKR_QP_OCC])) {
        vkCmdBeginQuery(cb, R.q_pool[VKR_QP_OCC], R.q_idx[VKR_QP_OCC], g_vk.occlusion_precise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
        R.q_active[VKR_QP_OCC] = 1;
    }
    if (q->ctr_on[VKR_C_TF_WRITTEN] && g_vk.xfb_query && !R.q_active[VKR_QP_XFB] && vkr_sub_query(VKR_QP_XFB, &R.q_pool[VKR_QP_XFB], &R.q_idx[VKR_QP_XFB])) {
        vkCmdBeginQueryIndexedEXT(cb, R.q_pool[VKR_QP_XFB], R.q_idx[VKR_QP_XFB], 0, 0);
        R.q_active[VKR_QP_XFB] = 1;
    }
    int stats = q->ctr_on[VKR_C_PRIM_GEN]; for (int i = 0; i < VKR_NSTATS; i++) stats |= q->ctr_on[VKR_C_STAT0 + i];
    if (q->ctr_on[VKR_C_PRIM_GEN] && q->rast_discard) VKR_RED_ONCE("PRIMITIVES_GENERATED under rasterizer discard: the clipper counts none");
    if (stats && !R.q_active[VKR_QP_STAT] && vkr_sub_query(VKR_QP_STAT, &R.q_pool[VKR_QP_STAT], &R.q_idx[VKR_QP_STAT])) {
        vkCmdBeginQuery(cb, R.q_pool[VKR_QP_STAT], R.q_idx[VKR_QP_STAT], 0);
        R.q_active[VKR_QP_STAT] = 1;
    }
}
static int counter_kind(uint32_t type) {   // VKR_C_* of an NVN counter the replay counts with queries; -1 = none
    if (type == NVN_COUNTER_TYPE_SAMPLES_PASSED) return VKR_C_SAMPLES;
    if (type == 0xE && g_vk.xfb_query) return VKR_C_TF_WRITTEN;   // NVN_COUNTER_TYPE_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN
    if (type == 0xD && (g_vk.stat_bits & VK_QUERY_PIPELINE_STATISTIC_CLIPPING_INVOCATIONS_BIT)) return VKR_C_PRIM_GEN;   // NVN_COUNTER_TYPE_PRIMITIVES_GENERATED
    if (type >= 2 && type < 2 + VKR_NSTATS && (vkr_stat_bit[type - 2] & g_vk.stat_bits)) {
        if (type == 5) VKR_RED_ONCE("TESS_CONTROL_SHADER_INVOCATIONS counts hull shader patches (Vulkan's statistic), not invocations");
        return VKR_C_STAT0 + (int)type - 2;
    }
    return -1;
}
static void counter_reset(uint32_t type) {
    int c = counter_kind(type);
    if (c < 0) {
        VKR_RED_ONCE("ResetCounter of counter type %u is not replayed (%s): reports of it write 0", type, type == 0xF ? "ZCULL_STATS: no Vulkan equivalent" : type == 9 ? "TESS_EVALUATION_SHADER_PRIMITIVES: no Vulkan statistic" :
                      type == 0xE ? "no transform feedback queries on this device" : "no pipelineStatisticsQuery on this device, or its stage");
        return;
    }
    seg_end(qp_of(c)); cur()->ctr_on[c] = 1;
    vkr_sub_post_query(VKR_Q_ZERO, cur()->ctr, c, VK_NULL_HANDLE, 0, 0);
}

// ---------- the render condition (SetRenderEnable / SetRenderEnableConditional) ----------
// Evaluated here on the CPU, as nvn_mtl.m does (Metal has no predication; VK_EXT_conditional_rendering tests one 32-bit word against zero, not two 64-bit counters for
// equality): from guest memory once the reports that write the operands have completed. A report still in flight is known by what it will write (a timestamp report's counter
// is 0, ReportValue its value); a samples-passed result is unknown until it lands, and an unknown operand draws (occlusion culling only saves work). In a block evaluated
// false, draws and clears are dropped
typedef struct { uint64_t addr, fence, value; int known; } rc_ent;
enum { RC_N = 1024, RC_PROBE = 8 };
static rc_ent g_rc[RC_N]; static uint64_t g_rc_over;   // g_rc_over: a report found no slot; every operand is unknown until its fence completed
// known: 1 the report will write value, 0 unknown until it lands, -1 never known (counter kinds the replay does not implement write a placeholder 0)
static void rc_note(uint64_t addr, int known, uint64_t value) {
    uint64_t f = vkr_fence_next(), done = vkr_completed(); uint32_t h = (uint32_t)((addr >> 3) * 0x9E3779B1u) % RC_N;
    for (int k = 0; k < RC_PROBE; k++) {
        rc_ent *e = &g_rc[(h + k) % RC_N];
        if (e->addr == addr || !e->addr || e->fence <= done) { *e = (rc_ent){addr, known < 0 ? UINT64_MAX : f, value, known > 0}; return; }
    }
    g_rc_over = f;
}
static int rc_value(uint64_t addr, uint64_t *v) {   // 0 = unknown now
    uint64_t done = vkr_completed(); uint32_t h = (uint32_t)((addr >> 3) * 0x9E3779B1u) % RC_N;
    if (g_rc_over > done) return 0;
    for (int k = 0; k < RC_PROBE; k++) {
        rc_ent *e = &g_rc[(h + k) % RC_N];
        if (e->addr == addr && e->fence > done) { *v = e->value; return e->known; }
    }
    if (!addr || !mtl_addr(addr, 8, &(void *){0}, &(uint64_t){0})) return 0;   // not guest memory the replay knows
    *v = *(const volatile uint64_t *)(uintptr_t)addr;
    return 1;
}
static void render_cond(const p_render_cond *rc) {
    if (rc->mode >= 2) { cur()->rc_skip = rc->mode == 3; return; }
    uint64_t x = 0, y = 0; int known = rc_value(rc->addr, &x) & rc_value(rc->addr + 16, &y);
    cur()->rc_skip = known && (rc->mode ? x == y : x != y);   // mode 0 draws if equal, 1 if not equal
}

// The capture active in the pass ends with it: its counters (the bytes written to each buffer) go to the game's control buffer, words 0-3, which NVN keeps as the buffers' offsets
static void xfb_end(void) {
    if (!R.xfb_active) return;
    VkBuffer cb4[4]; VkDeviceSize co[4]; void *b; uint64_t o;
    if (mtl_addr(R.xfb_ctl, 16, &b, &o) && !(o & 3)) {
        for (int i = 0; i < R.xfb_n; i++) { cb4[i] = R.xfb_used[i] ? (VkBuffer)b : VK_NULL_HANDLE; co[i] = o + 4 * (VkDeviceSize)i; }
        vkCmdEndTransformFeedbackEXT(vkr_cb(), 0, (uint32_t)R.xfb_n, cb4, co);
        vkr_pool_note_gpu_write(R.xfb_ctl, 16);
    } else { VKR_RED_ONCE("a transform feedback control buffer at %#llx is in no memory pool (or not 4-byte aligned): its offsets are not kept", (unsigned long long)R.xfb_ctl); vkCmdEndTransformFeedbackEXT(vkr_cb(), 0, 0, NULL, NULL); }
    R.xfb_active = 0;
}
static void pass_end_raw(void) {
    if (!R.open) return;
    xfb_end();
    occ_end();
    vkCmdEndRendering(vkr_cb());
    R.open = 0; R.need_barrier = 1;
}
static int pass_begin(void) {
    if (R.open) return 1;
    qstate *q = cur();
    VkCommandBuffer cb = vkr_cb();
    barrier_if_needed(cb);
    uint32_t w = 0, h = 0;
    if (!rt_size(&w, &h)) {   // no target: a pass of the viewport's size (rasterizer side effects only)
        w = q->vp[0][2] > 0 ? (uint32_t)q->vp[0][2] : 1; h = q->vp[0][3] > 0 ? (uint32_t)q->vp[0][3] : 1;
    }
    VkRenderingAttachmentInfo ca[8], da = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}, sa = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    for (int i = 0; i < q->rt_n; i++) {
        ca[i] = (VkRenderingAttachmentInfo){VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        vkr_tex *x = q->has_col[i] ? vkr_tex_get(&q->col[i]) : NULL;
        if (!x) continue;
        vkr_tex_use(cb, x, VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL);
        x->gpu_written = 1; x->cpu_dirty = 0;
        ca[i].imageView = vkr_tex_view2(x, q->has_cview[i] ? &q->cview[i] : NULL, 1);
        ca[i].imageLayout = VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL;
        ca[i].loadOp = R.clr_c[i] ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ca[i].clearValue.color = R.clr_v[i];
    }
    int has_d = 0, has_s = 0;
    if (q->has_dep) {
        vkr_tex *x = vkr_tex_get(&q->dep);
        if (x) {
            vkr_tex_use(cb, x, VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL);
            x->gpu_written = 1; x->cpu_dirty = 0;
            VkImageView v = vkr_tex_view2(x, q->has_dview ? &q->dview : NULL, 1);
            has_d = (x->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) != 0; has_s = (x->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) != 0;
            VkClearValue cv; cv.depthStencil.depth = R.clr_depth; cv.depthStencil.stencil = R.clr_stencil;
            da = (VkRenderingAttachmentInfo){VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, NULL, v, VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL, 0, VK_NULL_HANDLE, 0,
                                             R.clr_d ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE, cv};
            sa = da; sa.loadOp = R.clr_s ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        }
    }
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO, NULL, 0, {{0, 0}, {w, h}}, 1, 0, (uint32_t)q->rt_n, ca, has_d ? &da : NULL, has_s ? &sa : NULL};
    vkCmdBeginRendering(cb, &ri);
    memset(R.clr_c, 0, sizeof R.clr_c); R.clr_d = R.clr_s = 0;
    R.open = 1; R.w = w; R.h = h;
    R.dirty |= D_SC | D_VP;   // scissors are clamped to the render area
    return 1;
}
void vkr_exec_end_pass(void) {
    if (!R.open && pending_clears()) pass_begin();   // clears that waited for a pass still happen
    pass_end_raw();
}
void vkr_exec_sub_begin(void) {
    memset(R.set, 0, sizeof R.set); memset(R.set_layout, 0, sizeof R.set_layout);
    for (int i = 0; i < VKR_STAGES; i++) { free(R.last[i]); R.last[i] = NULL; R.nlast[i] = 0; }
    R.pipe = VK_NULL_HANDLE; R.dirty = D_ALL; R.need_barrier = 1; R.sup_buf = VK_NULL_HANDLE; R.open = 0; R.cpipe = VK_NULL_HANDLE; R.xfb_active = 0;
    memset(R.q_active, 0, sizeof R.q_active); memset(R.push_ok, 0, sizeof R.push_ok);
}
void vkr_exec_sub_end(void) {
    vkr_exec_end_pass();
    barrier_host(vkr_cb());
}

// ---------- clears ----------
// The clear rectangle: the scissor within the target. full: it covers the target
static VkRect2D clear_rect(uint32_t w, uint32_t h, int *full) {
    qstate *q = cur();
    int64_t x0 = q->sc.x > 0 ? q->sc.x : 0, y0 = q->sc.y > 0 ? q->sc.y : 0;
    int64_t x1 = (int64_t)q->sc.x + q->sc.w, y1 = (int64_t)q->sc.y + q->sc.h;
    if (x1 > w) x1 = w;
    if (y1 > h) y1 = h;
    if (x1 < x0) x1 = x0;
    if (y1 < y0) y1 = y0;
    *full = x0 == 0 && y0 == 0 && x1 == w && y1 == h;
    return (VkRect2D){{(int32_t)x0, (int32_t)y0}, {(uint32_t)(x1 - x0), (uint32_t)(y1 - y0)}};
}
static void clear_color(const p_clear_color *c) {
    if (cur()->rc_skip) return;
    qstate *q = cur();
    if (c->index < 0 || c->index >= q->rt_n || !q->has_col[c->index] || !(c->mask & 0xf)) return;
    if ((c->mask & 0xf) != 0xf) { VKR_RED_ONCE("a color clear with channel mask %#x is not replayed (only whole-pixel clears are; it needs a masked draw)", c->mask); return; }
    vkr_tex *x = vkr_tex_get(&q->col[c->index]); if (!x) return;
    uint32_t w, h; if (!rt_size(&w, &h)) return;
    int full; VkRect2D rc = clear_rect(w, h, &full);
    if (!rc.extent.width || !rc.extent.height) return;
    VkClearColorValue v = clear_value(x->fmt, c->rgba);
    if (!R.open && full) { R.clr_c[c->index] = 1; R.clr_v[c->index] = v; return; }
    pass_begin();
    VkClearAttachment a = {VK_IMAGE_ASPECT_COLOR_BIT, (uint32_t)c->index, {.color = v}};
    VkClearRect r = {rc, 0, 1};
    vkCmdClearAttachments(vkr_cb(), 1, &a, 1, &r);
}
static void clear_ds(const p_clear_ds *c) {
    if (cur()->rc_skip) return;
    qstate *q = cur();
    if (!q->has_dep) return;
    vkr_tex *x = vkr_tex_get(&q->dep); if (!x) return;
    int d = c->depth_mask && (x->aspect & VK_IMAGE_ASPECT_DEPTH_BIT), s = (c->stencil_mask & 0xff) && (x->aspect & VK_IMAGE_ASPECT_STENCIL_BIT);
    if (s && (c->stencil_mask & 0xff) != 0xff) { VKR_RED_ONCE("a stencil clear with write mask %#x clears every stencil bit", c->stencil_mask); }
    if (!d && !s) return;
    uint32_t w, h; if (!rt_size(&w, &h)) return;
    int full; VkRect2D rc = clear_rect(w, h, &full);
    if (!rc.extent.width || !rc.extent.height) return;
    float depth = c->depth < 0.f ? 0.f : c->depth > 1.f ? 1.f : c->depth;
    if (!R.open && full) {
        if (d) { R.clr_d = 1; R.clr_depth = depth; }
        if (s) { R.clr_s = 1; R.clr_stencil = (uint32_t)c->stencil & 0xff; }
        return;
    }
    pass_begin();
    VkClearAttachment a = {(d ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (s ? VK_IMAGE_ASPECT_STENCIL_BIT : 0), 0, {.depthStencil = {depth, (uint32_t)c->stencil & 0xff}}};
    VkClearRect r = {rc, 0, 1};
    vkCmdClearAttachments(vkr_cb(), 1, &a, 1, &r);
}

// ---------- NVN enums to Vulkan ----------
static VkBlendFactor blend_factor(unsigned f) {
    switch (f) {
        case 1: return VK_BLEND_FACTOR_ZERO; case 2: return VK_BLEND_FACTOR_ONE;
        case 3: return VK_BLEND_FACTOR_SRC_COLOR; case 4: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case 5: return VK_BLEND_FACTOR_SRC_ALPHA; case 6: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case 7: return VK_BLEND_FACTOR_DST_ALPHA; case 8: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case 9: return VK_BLEND_FACTOR_DST_COLOR; case 0xa: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case 0xb: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
        case 0x10: case 0x11: case 0x12: case 0x13:
            if (!g_vk.dual_src) { VKR_RED_ONCE("dual-source blending without the device feature: factor %#x is taken as ONE", f); return VK_BLEND_FACTOR_ONE; }
            return f == 0x10 ? VK_BLEND_FACTOR_SRC1_COLOR : f == 0x11 ? VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR : f == 0x12 ? VK_BLEND_FACTOR_SRC1_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
        case 0x61: return VK_BLEND_FACTOR_CONSTANT_COLOR; case 0x62: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
        case 0x63: return VK_BLEND_FACTOR_CONSTANT_ALPHA; case 0x64: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
        default: VKR_RED_ONCE("blend factor %#x is not an NVN blend function: taken as ONE", f); return VK_BLEND_FACTOR_ONE;
    }
}
static VkBlendOp blend_op(unsigned e) { if (e >= 1 && e <= 5) return (VkBlendOp)(e - 1); VKR_RED_ONCE("blend equation %u: taken as ADD", e); return VK_BLEND_OP_ADD; }
static VkCompareOp cmp(unsigned f) { return f >= 1 && f <= 8 ? (VkCompareOp)(f - 1) : VK_COMPARE_OP_ALWAYS; }
static VkStencilOp sop(unsigned o) { return o >= 1 && o <= 8 ? (VkStencilOp)(o - 1) : VK_STENCIL_OP_KEEP; }
// NVN primitive → Vulkan topology; 0xff = drawn another way (quads and line loops, below)
static const uint8_t k_topo[15] = {VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST, 0xff, VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
    VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN, 0xff, 0xff, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN, VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY,
    VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY, VK_PRIMITIVE_TOPOLOGY_PATCH_LIST};
static int topo_class(VkPrimitiveTopology t) {
    switch (t) {
        case VK_PRIMITIVE_TOPOLOGY_POINT_LIST: return 0;
        case VK_PRIMITIVE_TOPOLOGY_LINE_LIST: case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP: case VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY: case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY: return 1;
        case VK_PRIMITIVE_TOPOLOGY_PATCH_LIST: return 3;
        default: return 2;
    }
}

// ---------- dynamic state ----------
static void set_dynamic(VkCommandBuffer cb, VkPrimitiveTopology topo) {
    qstate *q = cur();
    // viewports past the first (a shader's ViewportIndex picks one; multiViewport): as many as were set, each with the one depth range (the record keeps SetDepthRanges' first
    // only) and, as the record keeps only the first scissor too, the scissor on viewport 0 and the whole target on the others; their counts must match
    uint32_t nvp = g_vk.multi_viewport && q->nvp > 1 ? (uint32_t)q->nvp : 1;
    if (q->nvp > 1 && !g_vk.multi_viewport) VKR_RED_ONCE("viewports past the first are not replayed (no multiViewport on this device)");
    if (R.dirty & D_VP) {
        float n = q->dr[0], f = q->dr[1];
        if (n < 0.f || n > 1.f || f < 0.f || f > 1.f) { VKR_RED_ONCE("depth range [%g, %g] is clamped to [0, 1] (VK_EXT_depth_range_unrestricted is not used)", n, f); n = n < 0.f ? 0.f : n > 1.f ? 1.f : n; f = f < 0.f ? 0.f : f > 1.f ? 1.f : f; }
        VkViewport v[16];
        for (uint32_t i = 0; i < nvp; i++) {
            float x = q->vp[i][0], y = q->vp[i][1], w = q->vp[i][2], h = q->vp[i][3];
            if (w <= 0.f || h <= 0.f) { w = (float)R.w; h = (float)R.h; x = y = 0.f; }   // no viewport set: the target
            // the swizzle: NEGATIVE_Y alone (clip y negated, how a GL-heritage renderer flips its picture; Absolum) mirrors the viewport, as nvn_mtl.m does; any other swizzle
            // needs VK_NV_viewport_swizzle, which only NVIDIA's drivers have (not Adreno): drawn unswizzled
            uint32_t sw; memcpy(&sw, q->vp_sw[i], 4);
            int flip = !q->origin_ll;
            if (sw == 0x100) flip = !flip;
            else if (sw) VKR_RED_ONCE("viewport swizzle %d,%d,%d,%d is not replayed (only NEGATIVE_Y on y; VK_NV_viewport_swizzle is NVIDIA's): drawn unswizzled", q->vp_sw[i][0], q->vp_sw[i][1] ^ 2, q->vp_sw[i][2] ^ 4, q->vp_sw[i][3] ^ 6);
            v[i] = !flip ? (VkViewport){x, y, w, h, n, f} : (VkViewport){x, y + h, w, -h, n, f};
        }
        vkCmdSetViewportWithCount(cb, nvp, v);
    }
    if (R.dirty & D_SC) {
        int64_t x0 = q->sc.x > 0 ? q->sc.x : 0, y0 = q->sc.y > 0 ? q->sc.y : 0, x1 = (int64_t)q->sc.x + q->sc.w, y1 = (int64_t)q->sc.y + q->sc.h;
        if (x1 > R.w) x1 = R.w;
        if (y1 > R.h) y1 = R.h;
        if (x1 < x0) x1 = x0;
        if (y1 < y0) y1 = y0;
        VkRect2D s[16] = {{{(int32_t)x0, (int32_t)y0}, {(uint32_t)(x1 - x0), (uint32_t)(y1 - y0)}}};
        for (uint32_t i = 1; i < nvp; i++) s[i] = (VkRect2D){{0, 0}, {R.w, R.h}};
        vkCmdSetScissorWithCount(cb, nvp, s);
    }
    vkCmdSetPrimitiveTopology(cb, topo);
    if (R.dirty & D_RAST) {
        vkCmdSetCullMode(cb, (VkCullModeFlags)q->poly.cull);
        int ccw = q->poly.front == 1;
        if (q->origin_ll) ccw = !ccw;   // the picture is stored bottom row first: the winding is mirrored
        vkCmdSetFrontFace(cb, ccw ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE);
        vkCmdSetRasterizerDiscardEnable(cb, q->rast_discard != 0);
        float lw = q->line_width;
        if (lw != 1.f && !g_vk.wide_lines) { VKR_RED_ONCE("line width %g is drawn as 1 (no wideLines)", lw); lw = 1.f; }
        vkCmdSetLineWidth(cb, lw);
        vkCmdSetDepthBiasEnable(cb, (q->poly.offset_en >> (q->poly.mode < 3 ? q->poly.mode : 2) & 1) != 0);
    }
    // primitive restart: Vulkan restarts at the all-ones index of strips and fans only
    int strip = topo == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP || topo == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP || topo == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN ||
                topo == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY || topo == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY;
    vkCmdSetPrimitiveRestartEnable(cb, q->restart.on && strip);
    if (R.dirty & D_BIAS) { float cl = q->po.clamp; if (cl != 0.f && !g_vk.depth_bias_clamp) { VKR_RED_ONCE("polygon offset clamp %g without depthBiasClamp: unclamped", cl); cl = 0.f; } vkCmdSetDepthBias(cb, q->po.units, cl, q->po.factor); }
    if (R.dirty & D_DS) {
        vkCmdSetDepthTestEnable(cb, q->ds.dt); vkCmdSetDepthWriteEnable(cb, q->ds.dw); vkCmdSetDepthCompareOp(cb, cmp(q->ds.df));
        vkCmdSetStencilTestEnable(cb, q->ds.st);
        vkCmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_BIT, sop(q->ds.fail_f), sop(q->ds.zpass_f), sop(q->ds.zfail_f), cmp(q->ds.sf_f));
        vkCmdSetStencilOp(cb, VK_STENCIL_FACE_BACK_BIT, sop(q->ds.fail_b), sop(q->ds.zpass_b), sop(q->ds.zfail_b), cmp(q->ds.sf_b));
        for (int f = 0; f < 2; f++) {
            VkStencilFaceFlags face = f ? VK_STENCIL_FACE_BACK_BIT : VK_STENCIL_FACE_FRONT_BIT;
            vkCmdSetStencilCompareMask(cb, face, q->st_cmp[f]); vkCmdSetStencilWriteMask(cb, face, q->st_wm[f]); vkCmdSetStencilReference(cb, face, q->st_ref[f]);
        }
    }
    if (R.dirty & D_BLENDC) vkCmdSetBlendConstants(cb, q->blend_color);
    if (R.dirty & D_DBND) {
        int on = q->dbnd.on && g_vk.depth_bounds;
        if (q->dbnd.on && !g_vk.depth_bounds) VKR_RED_ONCE("the depth bounds test is not replayed (no depthBounds on this device)");
        vkCmdSetDepthBoundsTestEnable(cb, on);
        float lo = q->dbnd.lo < 0.f ? 0.f : q->dbnd.lo > 1.f ? 1.f : q->dbnd.lo, hi = q->dbnd.hi < 0.f ? 0.f : q->dbnd.hi > 1.f ? 1.f : q->dbnd.hi;
        vkCmdSetDepthBounds(cb, lo, hi < lo ? lo : hi);
    }
    R.dirty = 0;
}

// ---------- resources of a draw ----------
// The support buffer (Ryujinx's SupportBuffer, the translator's "support" binding): no alpha test, no BGRA targets, the viewport's inverse and size, render scales 1
static int support_block(VkBuffer *buf, VkDeviceSize *off) {
    qstate *q = cur();
    float w = q->vp[0][2] > 0 ? q->vp[0][2] : (float)R.w, h = q->vp[0][3] > 0 ? q->vp[0][3] : (float)R.h;
    if (R.sup_buf && R.sup_w == w && R.sup_h == h) { *buf = R.sup_buf; *off = R.sup_off; return 1; }
    void *map;
    if (!vkr_scratch(1392, g_vk.props.limits.minUniformBufferOffsetAlignment, buf, off, &map)) return 0;
    uint8_t *b = map; memset(b, 0, 1392);
    float vi[4] = {2.f / w, 2.f / h, 1.f, 0.f}, vs[4] = {w, h, 1.f, 0.f};
    memcpy(b + 144, vi, 16); memcpy(b + 160, vs, 16);
    for (int i = 0; i < 73; i++) { float one = 1.f; memcpy(b + 192 + 16 * i, &one, 4); }
    R.sup_buf = *buf; R.sup_off = *off; R.sup_w = w; R.sup_h = h;
    return 1;
}
// The push constant block of a stage group (graphics 0, compute 1) as a uniform buffer, copied from the queue's state once per change in a submission (nvn_mtl.m NVN_RB_PUSH)
static int push_block(int g, VkBuffer *buf, VkDeviceSize *off) {
    if (!R.push_ok[g]) {
        void *map;
        if (!vkr_scratch(sizeof cur()->push[g], g_vk.props.limits.minUniformBufferOffsetAlignment, &R.push_buf[g], &R.push_off[g], &map)) return 0;
        memcpy(map, cur()->push[g], sizeof cur()->push[g]); R.push_ok[g] = 1;
    }
    *buf = R.push_buf[g]; *off = R.push_off[g]; return 1;
}
// One stage's descriptors as slots; returns -1 when the draw cannot be made (a binding this replay cannot fill), else whether a texture must leave the pass (needs a layout change)
typedef struct { vkr_tex *x; VkImageLayout layout; } tex_use;   // a texture a stage reads (SHADER_READ_ONLY_OPTIMAL) or an image it reads and writes (GENERAL)
static int stage_slots(int st, const vkr_shader *s, dslot *out, tex_use *uses, int *nuse, VkCommandBuffer cb, int probe_only) {
    qstate *q = cur();
    int leave = 0;
    for (int i = 0; i < s->nb; i++) {
        const vkr_binding *b = &s->b[i];
        dslot *d = &out[i]; memset(d, 0, sizeof *d); d->type = b->type;
        switch (b->kind) {
            case VKR_BIND_SAMP_TEX: break;   // the texture's binding writes the combined descriptor
            case VKR_BIND_CBUF: {
                range_t r = b->reg >= 0 && b->reg < UBO_SLOTS ? q->ubo[st][b->reg] : (range_t){0, 0};
                void *buf; uint64_t off;
                if (r.addr && r.size && mtl_addr(r.addr, r.size, &buf, &off)) {
                    if (off % g_vk.props.limits.minUniformBufferOffsetAlignment) VKR_RED_ONCE("a uniform buffer at %#llx is not aligned to the device's %llu bytes", (unsigned long long)r.addr, (unsigned long long)g_vk.props.limits.minUniformBufferOffsetAlignment);
                    d->buf = (VkBuffer)buf; d->off = off; d->range = r.size < g_vk.props.limits.maxUniformBufferRange ? r.size : g_vk.props.limits.maxUniformBufferRange;
                } else {
                    if (r.addr) VKR_RED_ONCE("uniform buffer %#llx (stage %d slot %d) is in no memory pool: zeros are bound", (unsigned long long)r.addr, st, b->reg);
                    d->buf = g_zero.buf; d->off = 0; d->range = 65536;
                }
                break;
            }
            case VKR_BIND_C1: d->buf = s->has_c1 ? s->c1.buf : g_zero.buf; d->off = 0; d->range = 65536; break;
            case VKR_BIND_DRVCB:
                if (b->reg == DMSH_PUSH_BANK) { if (!push_block(st == VKR_CS, &d->buf, &d->off)) return -1; d->range = sizeof q->push[0]; break; }   // NVN2 push constants, c[24]
                VKR_RED_ONCE("the driver bank c%d is bound as zeros (the c0 / c2 driver tables are not filled on Vulkan yet)", b->reg);
                d->buf = g_zero.buf; d->off = 0; d->range = 65536; break;
            case VKR_BIND_TBIAS:   // the buffer textures' element offsets: 0, as every texel buffer view starts at its texture's own address (vkr_tex_buffer_view)
                d->buf = g_zero.buf; d->off = 0; d->range = 65536; break;
            case VKR_BIND_SBUF_PUSH: {   // a storage buffer whose address the game pushed (c[24] at byte off): the rest of its memory pool from there
                uint64_t a = 0; void *buf; uint64_t off;
                if (b->off >= 0 && b->off + 8 <= (int)sizeof q->push[0]) memcpy(&a, q->push[st == VKR_CS] + b->off, 8);
                VkDeviceSize al = g_vk.props.limits.minStorageBufferOffsetAlignment ? g_vk.props.limits.minStorageBufferOffsetAlignment : 1;
                if (a && mtl_addr(a, MTL_LEN_UNKNOWN, &buf, &off) && !(off % al)) {
                    vkr_pool *pl; uint64_t po; VkDeviceSize n = vkr_pool_find(a, 1, &pl, &po) ? pl->size - po : 65536;
                    d->buf = (VkBuffer)buf; d->off = off; d->range = n < g_vk.props.limits.maxStorageBufferRange ? n : g_vk.props.limits.maxStorageBufferRange;
                    if (b->rw && !probe_only) vkr_pool_note_gpu_write(a, d->range);
                } else {
                    if (a) VKR_RED_ONCE("a pushed storage buffer address %#llx is in no memory pool (or not aligned): zeros are bound", (unsigned long long)a);
                    d->buf = g_zero.buf; d->off = 0; d->range = 65536;
                }
                break;
            }
            case VKR_BIND_TBUF: {   // a buffer texture in a texture slot: a uniform texel buffer over its storage
                if (b->type != VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER) { VKR_RED_ONCE("shader %s: a buffer texture of descriptor type %d", s->key, b->type); return -1; }
                uint64_t h = b->reg >= 0 && b->reg < TEX_SLOTS ? q->tex[st][b->reg] : 0;
                vkr_reg_tex rt;
                if (!probe_only) {
                    d->bv = h && vkr_reg_tex_get(q->tex_base + (int)(h & 0xfffff), &rt) ? vkr_tex_buffer_view(&rt.copy, 0) : VK_NULL_HANDLE;
                    if (!d->bv) { VKR_RED_ONCE("buffer texture ID %d (stage %d slot %d) has no texel buffer view: the %s is skipped", (int)(h & 0xfffff), st, b->reg, st == VKR_CS ? "dispatch" : "draw"); return -1; }
                }
                break;
            }
            case VKR_BIND_SUPPORT: if (!support_block(&d->buf, &d->off)) return -1; d->range = 1392; break;
            case VKR_BIND_TEX: {
                if (b->type != VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && b->type != VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) { VKR_RED_ONCE("texture binding of descriptor type %d is not bound yet", b->type); return -1; }
                int slot = b->reg; uint64_t h = slot >= 0 && slot < TEX_SLOTS ? q->tex[st][slot] : 0;
                vkr_reg_tex rt; int have = 0;
                int tid = (int)(h & 0xfffff), sid = (int)(h >> 20 & 0xfff);
                if (b->samp >= 0) sid = b->samp < SAMP_SLOTS ? (int)(q->samp[st][b->samp] >> 20 & 0xfff) : 0;   // handle type 2: the separate sampler slot's handle (sampler ID << 20)
                if (h || slot < NVN_SEPTEX_SLOT0) have = vkr_reg_tex_get(q->tex_base + tid, &rt);
                if (slot >= NVN_SEPTEX_SLOT0 && b->samp < 0 && b->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER)
                    VKR_RED_ONCE("a separate texture (slot %d) sampled with no separate sampler named by the reflection: a default sampler", slot);
                vkr_tex *x = have ? vkr_tex_get(&rt.copy) : NULL;
                d->view = VK_NULL_HANDLE;
                if (x) {
                    if (x->cpu_dirty || x->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) leave = 1;
                    if (!probe_only) {
                        d->view = vkr_tex_view3(x, rt.has_view ? &rt.view : NULL, 0, b->view_type);
                        uses[(*nuse)++] = (tex_use){x, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                    }
                } else if (h) VKR_RED_ONCE("texture ID %d (stage %d slot %d) is not registered: a black stand-in is bound", tid, st, slot);
                if (!probe_only) {
                    if (!d->view) { if (!g_dummy_ready) leave = 1; d->view = dummy_view(cb, b->view_type); if (!d->view) return -1; }
                    VkSampler smp = slot < NVN_SEPTEX_SLOT0 || b->samp >= 0 ? vkr_sampler_at(q->samp_base + sid) : VK_NULL_HANDLE;
                    d->samp = smp ? smp : vkr_default_sampler();
                } else if (!x && !g_dummy_ready) leave = 1;
                break;
            }
            case VKR_BIND_SAMP: {   // a separate sampler (nvnCommandBufferBindSeparateSampler: the handle is the sampler ID << 20)
                if (b->type != VK_DESCRIPTOR_TYPE_SAMPLER) { VKR_RED_ONCE("a separate sampler of descriptor type %d is not bound", b->type); return -1; }
                uint64_t h = b->reg >= 0 && b->reg < SAMP_SLOTS ? q->samp[st][b->reg] : 0;
                VkSampler smp = h ? vkr_sampler_at(q->samp_base + (int)(h >> 20 & 0xfff)) : VK_NULL_HANDLE;
                if (h && !smp) VKR_RED_ONCE("separate sampler ID %d (stage %d slot %d) is not registered: a default sampler", (int)(h >> 20 & 0xfff), st, b->reg);
                d->samp = smp ? smp : vkr_default_sampler();
                break;
            }
            case VKR_BIND_SBUF: {   // a storage buffer slot (nvnCommandBufferBindStorageBuffer)
                if (b->type != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) { VKR_RED_ONCE("a storage buffer of descriptor type %d is not bound", b->type); return -1; }
                range_t r = b->reg >= 0 && b->reg < SSBO_SLOTS ? q->ssbo[st][b->reg] : (range_t){0, 0};
                if (b->reg < 0) VKR_RED_ONCE("shader %s: a storage buffer in no slot (its address is not in the stage's c0 table): zeros are bound", s->key);
                void *buf; uint64_t off;
                VkDeviceSize al = g_vk.props.limits.minStorageBufferOffsetAlignment ? g_vk.props.limits.minStorageBufferOffsetAlignment : 1;
                if (r.addr && r.size && mtl_addr(r.addr, r.size, &buf, &off) && !(off % al)) {
                    d->buf = (VkBuffer)buf; d->off = off; d->range = r.size < g_vk.props.limits.maxStorageBufferRange ? r.size : g_vk.props.limits.maxStorageBufferRange;
                    if (b->rw && !probe_only) vkr_pool_note_gpu_write(r.addr, d->range);   // the copy backing copies it back at completion
                } else {
                    if (r.addr && r.size && mtl_addr(r.addr, r.size, &buf, &off)) VKR_RED_ONCE("a storage buffer at %#llx is not aligned to the device's %llu bytes (minStorageBufferOffsetAlignment): zeros are bound", (unsigned long long)r.addr, (unsigned long long)al);
                    else if (r.addr) VKR_RED_ONCE("storage buffer %#llx (stage %d slot %d) is in no memory pool: zeros are bound", (unsigned long long)r.addr, st, b->reg);
                    d->buf = g_zero.buf; d->off = 0; d->range = 65536;   // writes to it are lost (the zero buffer is the replay's own)
                }
                break;
            }
            case VKR_BIND_IMG: {   // an image slot (nvnCommandBufferBindImage: the handle is the image ID, registered in the texture pool by RegisterImage)
                uint64_t h = b->reg >= 0 && b->reg < IMG_SLOTS ? q->img[st][b->reg] : 0;
                if (b->type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER) {   // a buffer image: a storage texel buffer over the buffer texture's storage
                    vkr_reg_tex rt;
                    if (!probe_only) {
                        d->bv = h && vkr_reg_tex_get(q->tex_base + (int)(h & 0xfffff), &rt) ? vkr_tex_buffer_view(&rt.copy, 1) : VK_NULL_HANDLE;
                        if (!d->bv) { VKR_RED_ONCE("buffer image ID %d (stage %d slot %d) has no storage texel buffer view: skipped", (int)(h & 0xfffff), st, b->reg); return -1; }
                        if (b->rw) vkr_pool_note_gpu_write((uint64_t)(uintptr_t)rt.copy.mem, (uint64_t)rt.copy.d.width * (uint64_t)nvn_fmt_bpb(rt.copy.d.format, &(int){0}, &(int){0}));
                    }
                    break;
                }
                if (b->type != VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) { VKR_RED_ONCE("shader %s: an image of descriptor type %d is not bound", s->key, b->type); return -1; }
                vkr_reg_tex rt; vkr_tex *x = h && vkr_reg_tex_get(q->tex_base + (int)(h & 0xfffff), &rt) ? vkr_tex_get(&rt.copy) : NULL;
                if (!x) { VKR_RED_ONCE("image ID %d (stage %d slot %d) is not registered: the %s is skipped", (int)(h & 0xfffff), st, b->reg, st == VKR_CS ? "dispatch" : "draw"); return -1; }
                if (x->cpu_dirty || x->layout != VK_IMAGE_LAYOUT_GENERAL) leave = 1;
                if (!probe_only) {
                    d->view = vkr_tex_view3(x, rt.has_view ? &rt.view : NULL, 2, b->view_type);
                    if (!d->view) { VKR_RED_ONCE("image ID %d has no storage view (was it made with NVN_TEXTURE_FLAGS_IMAGE?): skipped", (int)(h & 0xfffff)); return -1; }
                    d->layout = VK_IMAGE_LAYOUT_GENERAL;
                    uses[(*nuse)++] = (tex_use){x, VK_IMAGE_LAYOUT_GENERAL};
                    if (b->rw) x->gpu_written = 1;
                }
                break;
            }
            default:
                VKR_LOG("[RED] [vk] shader %s: binding kind %s is not bound on Vulkan yet: the draw is skipped", s->key, b->kind_name);
                return -1;
        }
    }
    return leave;
}
static VkDescriptorSet stage_set(int st, const vkr_prog *pg, dslot *sl, int n) {
    const vkr_shader *s = pg->sh[st];
    if (R.set[st] && R.set_layout[st] == pg->set_layout[st] && R.nlast[st] == n && !memcmp(R.last[st], sl, sizeof *sl * (size_t)n)) return R.set[st];
    VkDescriptorSet ds = vkr_desc_alloc(pg->set_layout[st]);
    if (!ds) return VK_NULL_HANDLE;
    VkWriteDescriptorSet *w = calloc((size_t)n + 1, sizeof *w);
    VkDescriptorBufferInfo *bi = calloc((size_t)n + 1, sizeof *bi); VkDescriptorImageInfo *ii = calloc((size_t)n + 1, sizeof *ii);
    uint32_t nw = 0;
    for (int i = 0; i < n; i++) {
        const vkr_binding *b = &s->b[i];
        if (b->kind == VKR_BIND_SAMP_TEX) continue;
        w[nw] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, ds, (uint32_t)b->binding, 0, 1, b->type, NULL, NULL, NULL};
        if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) { bi[i] = (VkDescriptorBufferInfo){sl[i].buf, sl[i].off, sl[i].range}; w[nw].pBufferInfo = &bi[i]; }
        else if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER || b->type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER) w[nw].pTexelBufferView = &sl[i].bv;
        else { ii[i] = (VkDescriptorImageInfo){sl[i].samp, sl[i].view, sl[i].layout ? sl[i].layout : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}; w[nw].pImageInfo = &ii[i]; }
        nw++;
    }
    vkUpdateDescriptorSets(g_vk.dev, nw, w, 0, NULL);
    free(w); free(bi); free(ii);
    free(R.last[st]); R.last[st] = malloc(sizeof *sl * (size_t)(n ? n : 1)); memcpy(R.last[st], sl, sizeof *sl * (size_t)n); R.nlast[st] = n;
    R.set[st] = ds; R.set_layout[st] = pg->set_layout[st];
    return ds;
}

// ---------- transform feedback ----------
// NVN: BindTransformFeedbackBuffers, then Begin / Pause / Resume / End with the game's control buffer, whose words 0-3 hold each buffer's offset in bytes: exactly Vulkan's counter
// buffers. A Begin starts from offset 0 (no counters read); every capture after it starts from the offsets the one before wrote (xfb_end)
static void xfb_begin(VkCommandBuffer cb, const vkr_prog *pg) {
    qstate *q = cur();
    R.xfb_n = 0;
    for (uint32_t b = 0; b < 4; b++) {
        R.xfb_used[b] = 0;
        if (!pg->tf_stride[b]) continue;
        range_t r = q->tf_buf[b]; void *buf; uint64_t off;
        if (!r.addr || !r.size || !mtl_addr(r.addr, r.size, &buf, &off) || (off & 3)) { VKR_RED_ONCE("transform feedback buffer %u at %#llx is in no memory pool (or not 4-byte aligned): not captured", b, (unsigned long long)r.addr); continue; }
        VkDeviceSize sz = r.size & ~3ull;
        vkCmdBindTransformFeedbackBuffersEXT(cb, b, 1, (VkBuffer *)&buf, &off, &sz);
        vkr_pool_note_gpu_write(r.addr, r.size);
        R.xfb_used[b] = 1; R.xfb_n = (int)b + 1;
    }
    // counter buffers only for the buffers bound (VK_NULL_HANDLE for the others: their control words stay as they are, and a counter of an unbound buffer is undefined)
    VkBuffer cb4[4]; VkDeviceSize co[4]; void *b; uint64_t o;
    if (!q->tf_fresh && mtl_addr(q->tf_ctl, 16, &b, &o) && !(o & 3)) {
        for (int i = 0; i < R.xfb_n; i++) { cb4[i] = R.xfb_used[i] ? (VkBuffer)b : VK_NULL_HANDLE; co[i] = o + 4 * (VkDeviceSize)i; }
        vkCmdBeginTransformFeedbackEXT(cb, 0, (uint32_t)R.xfb_n, cb4, co);
    } else vkCmdBeginTransformFeedbackEXT(cb, 0, 0, NULL, NULL);
    q->tf_fresh = 0; q->tf_last_ctl = q->tf_ctl; q->tf_last_stride = pg->tf_stride[0];
    R.xfb_active = 1; R.xfb_ctl = q->tf_ctl;
}
static void tf_state(const p_tf_state *t) {
    qstate *q = cur();
    if (t->what == 0 || t->what == 3) {   // begin (offsets from 0), resume (from the control buffer's)
        if (q->tf_on) VKR_RED_ONCE("transform feedback begun while it is active");
        q->tf_on = 1; q->tf_ctl = t->ctl; q->tf_fresh = t->what == 0;
    } else if (t->what == 1 || t->what == 2) {   // end, pause: the active capture ends with its pass, its offsets kept in the control buffer
        if (R.xfb_active) pass_end_raw();
        else if (q->tf_on && q->tf_fresh) mtl_sub_fill(q->tf_ctl, 16, 0);   // begun and nothing drawn: the offsets are 0
        q->tf_on = 0; q->tf_fresh = 0;
    } else VKR_RED_ONCE("transform feedback state %d", t->what);
}

// ---------- draws ----------
// ind: an indirect draw's record; cnt: an indirect-count multi-draw's count (a u32 the GPU reads), with up to maxd records stride bytes apart from ind
typedef struct { int prim, indexed, itype; uint32_t count, first, instances, base_instance; int32_t base_vertex; uint64_t ibuf, ind, cnt; uint32_t maxd, stride; } draw_args;
static void draw(const draw_args *a) {
    if (cur()->rc_skip) return;
    qstate *q = cur();
    if (!q->prog) { VKR_RED_ONCE("a draw with no program bound: skipped"); return; }
    vkr_prog *pg = vkr_prog_get(q->prog);
    if (!pg) return;   // red line at the program's first use
    if (!pg->sh[0]) { VKR_RED_ONCE("a draw with a compute program bound to the graphics stages: skipped"); return; }
    if (a->prim < 0 || a->prim > 14) { VKR_RED_ONCE("draw primitive %d: skipped", a->prim); return; }
    int tess = pg->sh[3] && pg->sh[4];
    if ((a->prim == 0xe) != tess) { VKR_RED_ONCE("a draw of primitive %d with a program %s tessellation stages: skipped (patches go with a hull and a domain shader)", a->prim, tess ? "with" : "without"); return; }
    if (tess && (q->patch_n < 1 || q->patch_n > (int)g_vk.props.limits.maxTessellationPatchSize)) { VKR_RED_ONCE("patch size %d past the device's %u: skipped", q->patch_n, g_vk.props.limits.maxTessellationPatchSize); return; }
    if (!zero_ready()) return;
    VkCommandBuffer cb = vkr_cb();
    // the resources: a texture that needs an upload or a layout change leaves the pass first
    dslot *sl[VKR_STAGES] = {0}; tex_use uses[VKR_STAGES * 64]; int nuse = 0, leave = 0;
    for (int st = 0; st < VKR_STAGES; st++) {
        const vkr_shader *s = pg->sh[st]; if (!s) continue;
        if (s->nb > 64) { VKR_RED_ONCE("a shader with %d bindings (more than 64): skipped", s->nb); return; }
        sl[st] = calloc((size_t)s->nb + 1, sizeof **sl);
        int r = stage_slots(st, s, sl[st], uses, &nuse, cb, 1);
        if (r < 0) { for (int k = 0; k <= st; k++) free(sl[k]); return; }
        leave |= r;
    }
    if (leave && R.open) pass_end_raw();
    if (leave) barrier_if_needed(cb);
    nuse = 0;
    for (int st = 0; st < VKR_STAGES; st++) if (pg->sh[st]) stage_slots(st, pg->sh[st], sl[st], uses, &nuse, R.open ? VK_NULL_HANDLE : cb, 0);
    for (int i = 0; i < nuse; i++) {
        vkr_tex *x = uses[i].x;
        for (int c = 0; c < q->rt_n; c++) if (q->has_col[c] && q->col[c].serial == x->serial) VKR_RED_ONCE("a texture is sampled while it is a render target of the same pass (a feedback loop): undefined on Vulkan");
        if (x->cpu_dirty || x->layout != uses[i].layout) { if (R.open) pass_end_raw(); barrier_if_needed(cb); }
        if (!R.open) vkr_tex_use(cb, x, uses[i].layout); else vkr_sub_hold_tex(x);
    }
    pass_begin();
    // the pipeline
    vkr_pipe_key k; memset(&k, 0, sizeof k);
    k.prog = pg->serial; k.ncolor = (uint32_t)q->rt_n;
    uint32_t samples = 1;
    for (int i = 0; i < q->rt_n; i++) {
        vkr_tex *x = q->has_col[i] ? vkr_tex_get(&q->col[i]) : NULL;
        k.color[i] = x ? x->fmt : VK_FORMAT_UNDEFINED;
        if (x && x->t.d.samples > 1) samples = (uint32_t)x->t.d.samples;
        int en = (q->color.blend_en >> i & 1) && x && !fmt_int(x->fmt);
        const blend_st *bs = &q->blend[i];
        k.blend[i][0] = (uint32_t)en | (uint32_t)blend_factor(bs->src_rgb) << 1 | (uint32_t)blend_factor(bs->dst_rgb) << 6 | (uint32_t)blend_factor(bs->src_a) << 11 |
                        (uint32_t)blend_factor(bs->dst_a) << 16 | (uint32_t)blend_op(bs->eq_rgb) << 21 | (uint32_t)blend_op(bs->eq_a) << 24;
        if (en && bs->adv) VKR_RED_ONCE("advanced blend mode %d is drawn with the plain blend factors", (int)bs->adv);
        k.blend[i][1] = q->chmask.mask >> (4 * i) & 0xf;
    }
    if (q->has_dep) {
        vkr_tex *x = vkr_tex_get(&q->dep);
        if (x) { if (x->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) k.depth = x->fmt; if (x->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) k.stencil = x->fmt; if (x->t.d.samples > 1) samples = (uint32_t)x->t.d.samples; }
    }
    k.samples = samples;
    k.logic_en = q->color.logic_op != 3; k.logic_op = (uint8_t)q->color.logic_op;
    if (k.logic_en && !g_vk.logic_op) VKR_RED_ONCE("logic op %d without the logicOp feature: drawn as COPY", q->color.logic_op);
    k.poly_mode = (uint8_t)(q->poly.mode == 0 ? VK_POLYGON_MODE_POINT : q->poly.mode == 1 ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL);
    if (k.poly_mode != VK_POLYGON_MODE_FILL && !g_vk.fill_non_solid) { VKR_RED_ONCE("polygon mode %d without fillModeNonSolid: filled", q->poly.mode); k.poly_mode = VK_POLYGON_MODE_FILL; }
    k.depth_clamp = q->depth_clamp != 0;
    k.depth_gl = !g_depth_zero;
    k.depth_dcc = g_vk.dcc && g_dcc_use;
    if (k.depth_gl && !k.depth_dcc && !pg->sh[pg->sh[2] ? 2 : pg->sh[4] ? 4 : 0]->depth_spec) VKR_RED_ONCE("NVN's GL depth mode with neither depth clip control nor the shader's DMSH_VK_SPEC_DEPTH_GL constant: depth is taken as [0, 1]");
    k.alpha_to_coverage = q->ms.a2c != 0;
    k.alpha_func = (uint8_t)(q->color.alpha_func >= 1 && q->color.alpha_func <= 8 ? q->color.alpha_func : 8);   // NVN_ALPHA_FUNC_*, 8 always: the pixel shader's DMSH_VK_SPEC_ALPHA_FUNC
    k.patch_cp = (uint8_t)(tess ? q->patch_n : 0);
    VkPrimitiveTopology topo = (VkPrimitiveTopology)k_topo[a->prim];
    int special = k_topo[a->prim] == 0xff;   // quads, quad strips, line loops: drawn through an index list
    if (special) topo = a->prim == 2 ? VK_PRIMITIVE_TOPOLOGY_LINE_STRIP : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    k.topo_class = (uint8_t)topo_class(topo);
    // vertex input: the attributes the vertex shader reads
    const vkr_shader *vs = pg->sh[0];
    uint32_t used_bind = 0;
    for (uint32_t loc = 0; loc < 16; loc++) {
        if (!(vs->vin_mask >> loc & 1)) continue;
        va_st va; memcpy(&va, &q->vattr[loc], 4);
        const vkr_format *e = va.fmt ? vkr_fmt((int)va.fmt) : NULL;
        if (e && e->vtx) {
            k.vin[k.vin_n++] = (typeof(k.vin[0])){(uint8_t)loc, (uint8_t)va.stream, (uint16_t)va.offset, e->vtx};
            used_bind |= 1u << va.stream;
            if (e->vkind == VKR_FMT_SUBST) VKR_RED_ONCE("vertex format %s: %s", e->name, e->note ? e->note : "substituted");
        } else {
            if (va.fmt) VKR_RED_ONCE("vertex format %#x has no Vulkan vertex format: the attribute reads zeros", va.fmt);
            k.vin[k.vin_n++] = (typeof(k.vin[0])){(uint8_t)loc, 0xff, 0, VK_FORMAT_R32G32B32A32_SFLOAT};   // the zero stream, below
        }
    }
    int zero_bind = -1;
    for (uint32_t i = 0; i < k.vin_n; i++) if (k.vin[i].binding == 0xff) {
        if (zero_bind < 0) { for (int b = 15; b >= 0; b--) if (!(used_bind >> b & 1)) { zero_bind = b; break; } }
        k.vin[i].binding = (uint8_t)zero_bind;
    }
    if (zero_bind >= 0) used_bind |= 1u << zero_bind;
    k.vbind_mask = used_bind;
    for (int b = 0; b < 16; b++) if (used_bind >> b & 1) k.vdiv[b] = b == zero_bind ? 0 : q->vstream[b].divisor;
    VkPipeline pipe = vkr_pipe_get(&k, pg);
    for (int st = 0; st < VKR_STAGES; st++) if (!pipe) free(sl[st]);
    if (!pipe) return;
    // transform feedback: a capture stays active over the draws of one pipeline in one pass (no pipeline may be bound while one is); another pipeline ends the pass, and so the
    // capture, whose counters the next one begins from (after the pass's barrier)
    int cap = q->tf_on && pg->tf_any;
    if (cap && !g_vk.xfb) { VKR_RED_ONCE("transform feedback without VK_EXT_transform_feedback on this device: draws are not captured"); cap = 0; }
    if (R.xfb_active && pipe != R.pipe) { pass_end_raw(); pass_begin(); }
    if (pipe != R.pipe) { vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe); R.pipe = pipe; }
    if (pg->sh[1] && pg->sh[1]->push_size) vkCmdPushConstants(cb, pg->layout, VK_SHADER_STAGE_FRAGMENT_BIT, DMSH_VK_PUSH_ALPHA_REF, sizeof q->alpha_ref, &q->alpha_ref);
    if (cap && !R.xfb_active) xfb_begin(cb, pg);
    // descriptor sets
    for (int st = 0; st < VKR_STAGES; st++) {
        if (!pg->sh[st]) continue;
        if (!pg->sh[st]->nb) { free(sl[st]); continue; }
        VkDescriptorSet ds = stage_set(st, pg, sl[st], pg->sh[st]->nb);
        int set = vkr_prog_set_of(pg, st);
        if (ds && set >= 0) vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pg->layout, (uint32_t)set, 1, &ds, 0, NULL);
        free(sl[st]);
    }
    set_dynamic(cb, topo);
    // vertex buffers
    for (int b = 0; b < 16; b++) {
        if (!(used_bind >> b & 1)) continue;
        VkBuffer buf = g_zero.buf; VkDeviceSize off = 0, size = 65536, stride = 0;
        if (b != zero_bind) {
            range_t r = q->vbuf[b]; void *vb; uint64_t vo;
            if (r.addr && mtl_addr(r.addr, r.size ? r.size : 1, &vb, &vo)) { buf = (VkBuffer)vb; off = vo; size = r.size ? r.size : VK_WHOLE_SIZE; stride = q->vstream[b].stride; }
            else VKR_RED_ONCE("vertex stream %d at %#llx is in no memory pool: zeros are read", b, (unsigned long long)r.addr);
        }
        vkCmdBindVertexBuffers2(cb, (uint32_t)b, 1, &buf, &off, &size, &stride);
    }
    uint32_t inst = a->instances ? a->instances : 1;
    occ_begin(cb);
    if (a->ind && !a->indexed && !a->cnt && q->tf_last_ctl && a->ind == q->tf_last_ctl + 16) {   // DrawTransformFeedback: as many vertices as the capture wrote to buffer 0
        void *cbuf; uint64_t co;
        if (!g_vk.xfb_draw) { VKR_RED_ONCE("DrawTransformFeedback without transformFeedbackDraw: skipped"); return; }
        if (!q->tf_last_stride || !mtl_addr(q->tf_last_ctl, 4, &cbuf, &co) || (co & 3)) { VKR_RED_ONCE("DrawTransformFeedback: no capture of known stride, or its control buffer is in no memory pool: skipped"); return; }
        vkCmdDrawIndirectByteCountEXT(cb, inst, a->base_instance, (VkBuffer)cbuf, co, 0, q->tf_last_stride);
        return;
    }
    if (a->ind) {
        void *ib; uint64_t io;
        if (special) { VKR_RED_ONCE("indirect draws of quads and line loops are not replayed yet"); return; }
        uint32_t rec = a->indexed ? 20 : 16, nmax = a->cnt ? a->maxd : 1, stride = a->cnt && a->stride ? a->stride : rec;
        if (!mtl_addr(a->ind, (uint64_t)stride * (nmax - 1) + rec, &ib, &io)) { VKR_RED_ONCE("an indirect draw's arguments at %#llx are in no memory pool", (unsigned long long)a->ind); return; }
        if (io & 3) { VKR_RED_ONCE("an indirect draw's arguments at %#llx are not 4-byte aligned: skipped", (unsigned long long)a->ind); return; }
        void *cbuf = NULL; uint64_t co = 0;
        if (a->cnt && (!mtl_addr(a->cnt, 4, &cbuf, &co) || (co & 3))) { VKR_RED_ONCE("a multi-draw's count at %#llx is in no memory pool (or not 4-byte aligned): skipped", (unsigned long long)a->cnt); return; }
        if (a->indexed) {
            void *xb; uint64_t xo;
            if (a->itype == 0 && !g_vk.u8) { VKR_RED_ONCE("8-bit indices without VK_KHR_index_type_uint8: skipped"); return; }
            if (!mtl_addr(a->ibuf, MTL_LEN_UNKNOWN, &xb, &xo)) { VKR_RED_ONCE("an index buffer at %#llx is in no memory pool", (unsigned long long)a->ibuf); return; }
            vkCmdBindIndexBuffer(cb, (VkBuffer)xb, xo, a->itype == 0 ? VK_INDEX_TYPE_UINT8_EXT : a->itype == 1 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
            if (a->cnt) vkCmdDrawIndexedIndirectCount(cb, (VkBuffer)ib, io, (VkBuffer)cbuf, co, nmax, stride);
            else vkCmdDrawIndexedIndirect(cb, (VkBuffer)ib, io, 1, rec);
        } else if (a->cnt) vkCmdDrawIndirectCount(cb, (VkBuffer)ib, io, (VkBuffer)cbuf, co, nmax, stride);
        else vkCmdDrawIndirect(cb, (VkBuffer)ib, io, 1, rec);
        return;
    }
    if (special) {   // an index list in scratch memory: quads as two triangles each, quad strips the same way, a line loop closed by its first vertex
        if (a->indexed) { VKR_RED_ONCE("indexed quads, quad strips and line loops are not replayed yet (the index buffer would be rewritten on the GPU)"); return; }
        uint32_t n = a->count, m = 0;
        uint32_t cap = a->prim == 2 ? n + 1 : a->prim == 7 ? n / 4 * 6 : (n >= 4 ? (n - 2) / 2 * 6 : 0);
        if (!cap) return;
        VkBuffer xb; VkDeviceSize xo; void *map;
        if (!vkr_scratch((VkDeviceSize)cap * 4, 4, &xb, &xo, &map)) return;
        uint32_t *ix = map;
        if (a->prim == 2) { for (uint32_t i = 0; i < n; i++) ix[m++] = i; ix[m++] = 0; }
        else if (a->prim == 7) for (uint32_t i = 0; i + 3 < n; i += 4) { uint32_t t[6] = {i, i + 1, i + 2, i, i + 2, i + 3}; memcpy(ix + m, t, sizeof t); m += 6; }
        else for (uint32_t i = 0; i + 3 < n; i += 2) { uint32_t t[6] = {i, i + 1, i + 3, i, i + 3, i + 2}; memcpy(ix + m, t, sizeof t); m += 6; }
        vkCmdBindIndexBuffer(cb, xb, xo, VK_INDEX_TYPE_UINT32);
        vkCmdDrawIndexed(cb, m, inst, 0, (int32_t)a->first, a->base_instance);
        return;
    }
    if (a->indexed) {
        int isz = a->itype == 0 ? 1 : a->itype == 1 ? 2 : 4;
        if (a->itype == 0 && !g_vk.u8) { VKR_RED_ONCE("8-bit indices without VK_KHR_index_type_uint8: skipped"); return; }
        void *xb; uint64_t xo;
        if (!mtl_addr(a->ibuf, (uint64_t)a->count * (uint64_t)isz, &xb, &xo)) { VKR_RED_ONCE("an index buffer at %#llx is in no memory pool", (unsigned long long)a->ibuf); return; }
        if (q->restart.on) {
            uint32_t all = a->itype == 0 ? 0xffu : a->itype == 1 ? 0xffffu : 0xffffffffu;
            if (q->restart.index != all) VKR_RED_ONCE("primitive restart index %#x: Vulkan restarts only at all-ones", q->restart.index);
        }
        vkCmdBindIndexBuffer(cb, (VkBuffer)xb, xo, a->itype == 0 ? VK_INDEX_TYPE_UINT8_EXT : a->itype == 1 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
        vkCmdDrawIndexed(cb, a->count, inst, 0, a->base_vertex, a->base_instance);
    } else vkCmdDraw(cb, a->count, inst, a->first, a->base_instance);
}

// ---------- transfers ----------
static VkCommandBuffer transfer_begin(void) {
    vkr_exec_end_pass();
    VkCommandBuffer cb = vkr_cb();
    barrier_if_needed(cb);
    return cb;
}
static void transfer_end(void) { R.need_barrier = 1; }
static int buf_at(uint64_t addr, uint64_t n, VkBuffer *b, VkDeviceSize *off, const char *what) {
    void *vb; uint64_t o;
    if (!mtl_addr(addr, n ? n : 1, &vb, &o)) { VKR_LOG("[RED] [vk] %s: %#llx + %llu is in no memory pool", what, (unsigned long long)addr, (unsigned long long)n); return 0; }
    *b = (VkBuffer)vb; *off = o; return 1;
}
void vkr_copy_buffer(uint64_t src, uint64_t dst, uint64_t n) {
    if (!n) return;
    VkBuffer sb, db; VkDeviceSize so, dO;
    if (!buf_at(src, n, &sb, &so, "buffer copy source") || !buf_at(dst, n, &db, &dO, "buffer copy destination")) return;
    VkCommandBuffer cb = transfer_begin();
    VkBufferCopy c = {so, dO, n};
    vkCmdCopyBuffer(cb, sb, db, 1, &c);
    vkr_pool_note_gpu_write(dst, n);
    transfer_end();
}
void mtl_sub_copy(uint64_t src, uint64_t dst, uint64_t n) { vkr_copy_buffer(src, dst, n); }
void mtl_sub_fill(uint64_t dst, uint64_t n, uint32_t value) {
    if (!n) return;
    VkBuffer db; VkDeviceSize dO;
    if (!buf_at(dst, n, &db, &dO, "buffer clear")) return;
    if ((dO | n) & 3) { VKR_RED_ONCE("a buffer clear at %#llx + %llu is not 4-byte aligned: skipped", (unsigned long long)dst, (unsigned long long)n); return; }
    VkCommandBuffer cb = transfer_begin();
    vkCmdFillBuffer(cb, db, dO, n, value);
    vkr_pool_note_gpu_write(dst, n);
    transfer_end();
}
static void update_buffer(uint64_t dst, uint64_t n, const uint8_t *data) {
    if (!n) return;
    VkBuffer db; VkDeviceSize dO;
    if (!buf_at(dst, n, &db, &dO, "uniform buffer update")) return;
    VkCommandBuffer cb = transfer_begin();
    if (!((dO | n) & 3) && n <= 65536) vkCmdUpdateBuffer(cb, db, dO, n, data);
    else {   // through scratch memory
        VkBuffer sb; VkDeviceSize so; void *map;
        if (!vkr_scratch(n, 16, &sb, &so, &map)) return;
        memcpy(map, data, n);
        VkBufferCopy c = {so, dO, n};
        vkCmdCopyBuffer(cb, sb, db, 1, &c);
    }
    vkr_pool_note_gpu_write(dst, n);
    transfer_end();
}
// A buffer <-> texture copy region: the image subresource and the buffer layout. 0 = not possible (red line)
static int copy_region(vkr_tex *x, const view_t *v, uint8_t has_view, const NVNcopyRegion *r, int64_t row, int64_t img, VkBufferImageCopy *c, uint64_t *bytes) {
    const nvn_texdesc *d = &x->t.d;
    int bw = 1, bh = 1, bpb = nvn_fmt_bpb(d->format, &bw, &bh);
    const vkr_format *e = vkr_fmt(d->format);
    if (!bpb || !e || e->upload || x->fmt != e->tex) { VKR_RED_ONCE("a buffer / texture copy of format %#x (%s) on a substitute format is not written", d->format, e ? e->name : "?"); return 0; }
    if (x->aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) { VKR_RED_ONCE("buffer / texture copies of packed depth-stencil textures are not written"); return 0; }
    if (d->samples > 1) { VKR_RED_ONCE("buffer / texture copies of multisampled textures are not possible on Vulkan"); return 0; }
    uint32_t level = view_level(v, has_view), layer0 = has_view && v->set_layers ? v->min_layer : 0;
    int is3d = d->target == NVN_TEXTURE_TARGET_3D;
    uint32_t nz = r->depth > 0 ? (uint32_t)r->depth : 1;
    size_t tight = (size_t)((r->width + bw - 1) / bw) * bpb, rows = (size_t)((r->height + bh - 1) / bh);
    size_t rowb = row ? (size_t)row : tight, imgb = img ? (size_t)img : rowb * rows;
    if (rowb % (size_t)bpb || imgb % rowb) { VKR_RED_ONCE("a buffer / texture copy with row stride %zu and image stride %zu (not whole blocks and rows) is not written", rowb, imgb); return 0; }
    *c = (VkBufferImageCopy){0, (uint32_t)(rowb / (size_t)bpb * (size_t)bw), (uint32_t)(imgb / rowb * (size_t)bh), {x->aspect, level, is3d ? 0 : layer0 + (uint32_t)r->zoffset, is3d ? 1 : nz},
                             {r->xoffset, r->yoffset, is3d ? r->zoffset : 0}, {(uint32_t)r->width, (uint32_t)r->height, is3d ? nz : 1}};
    *bytes = (uint64_t)imgb * (nz - 1) + rowb * (rows - 1) + tight;
    return 1;
}
static void copy_b2t(const p_copy_b2t *o, uint32_t size) {
    if (!o->tex) return;
    vkr_tex *x = vkr_tex_get(o->tex); if (!x) return;
    const p_copy_strides *cs = copy_strides(o, size);
    VkBufferImageCopy c; uint64_t n;
    if (!copy_region(x, &o->view, o->has_view, &o->r, cs ? cs->row : 0, cs ? cs->image : 0, &c, &n)) return;
    VkBuffer sb; VkDeviceSize so;
    if (o->flags & DM_COPY_SNAPSHOT) {   // the bytes are in the record, after the strides (hle_nvn.c rec_staged_texture_upload)
        void *map;
        if (!vkr_scratch(n, 16, &sb, &so, &map)) return;
        memcpy(map, (const uint8_t *)o + COPY_STRIDES_OFF + sizeof(p_copy_strides), n);
    } else if (!buf_at(o->src, n, &sb, &so, "buffer-to-texture copy source")) return;
    c.bufferOffset = so;
    VkCommandBuffer cb = transfer_begin();
    vkr_tex_use(cb, x, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(cb, sb, x->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    x->gpu_written = 1;
    transfer_end();
}
static void copy_t2b(const p_copy_b2t *o, uint32_t size) {
    if (!o->tex) return;
    vkr_tex *x = vkr_tex_get(o->tex); if (!x) return;
    const p_copy_strides *cs = copy_strides(o, size);
    VkBufferImageCopy c; uint64_t n;
    if (!copy_region(x, &o->view, o->has_view, &o->r, cs ? cs->row : 0, cs ? cs->image : 0, &c, &n)) return;
    VkBuffer db; VkDeviceSize dO;
    if (!buf_at(o->src, n, &db, &dO, "texture-to-buffer copy destination")) return;
    c.bufferOffset = dO;
    VkCommandBuffer cb = transfer_begin();
    vkr_tex_use(cb, x, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    vkCmdCopyImageToBuffer(cb, x->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, db, 1, &c);
    vkr_pool_note_gpu_write(o->src, n);
    transfer_end();
}
static void copy_t2t(const p_copy_t2t *o) {
    if (!o->src || !o->dst) return;
    vkr_tex *s = vkr_tex_get(o->src), *d = vkr_tex_get(o->dst);
    if (!s || !d) return;
    if (s == d) { VKR_RED_ONCE("a texture copy within one texture is not written"); return; }
    VkCommandBuffer cb = transfer_begin();
    vkr_tex_use(cb, s, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    vkr_tex_use(cb, d, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    uint32_t sl = view_level(&o->sv, o->has_sv), dl = view_level(&o->dv, o->has_dv);
    uint32_t sl0 = o->has_sv && o->sv.set_layers ? o->sv.min_layer : 0, dl0 = o->has_dv && o->dv.set_layers ? o->dv.min_layer : 0;
    int s3 = s->t.d.target == NVN_TEXTURE_TARGET_3D, d3 = d->t.d.target == NVN_TEXTURE_TARGET_3D;
    uint32_t snz = o->sr.depth > 0 ? (uint32_t)o->sr.depth : 1, dnz = o->dr.depth > 0 ? (uint32_t)o->dr.depth : 1;
    VkImageSubresourceLayers ss = {s->aspect, sl, s3 ? 0 : sl0 + (uint32_t)o->sr.zoffset, s3 ? 1 : snz}, ds = {d->aspect, dl, d3 ? 0 : dl0 + (uint32_t)o->dr.zoffset, d3 ? 1 : dnz};
    if (o->flags & DM_COPY_RESOLVE) {
        VkImageResolve rv = {ss, {o->sr.xoffset, o->sr.yoffset, 0}, ds, {o->dr.xoffset, o->dr.yoffset, 0}, {(uint32_t)o->sr.width, (uint32_t)o->sr.height, 1}};
        vkCmdResolveImage(cb, s->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rv);
    } else if (o->sr.width == o->dr.width && o->sr.height == o->dr.height && snz == dnz && s->t.d.samples == d->t.d.samples) {
        VkImageCopy c = {ss, {o->sr.xoffset, o->sr.yoffset, s3 ? o->sr.zoffset : 0}, ds, {o->dr.xoffset, o->dr.yoffset, d3 ? o->dr.zoffset : 0},
                         {(uint32_t)o->sr.width, (uint32_t)o->sr.height, s3 ? snz : 1}};
        vkCmdCopyImage(cb, s->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    } else {   // a scaled copy: a blit (NVN_COPY_FLAGS_LINEAR_FILTER picks the filter)
        VkImageBlit b = {ss, {{o->sr.xoffset, o->sr.yoffset, 0}, {o->sr.xoffset + o->sr.width, o->sr.yoffset + o->sr.height, 1}},
                         ds, {{o->dr.xoffset, o->dr.yoffset, 0}, {o->dr.xoffset + o->dr.width, o->dr.yoffset + o->dr.height, 1}}};
        vkCmdBlitImage(cb, s->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b,
                       (o->flags & NVN_COPY_FLAGS_LINEAR_FILTER_BIT) && !vkr_fmt_is_depth(s->fmt) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
    }
    d->gpu_written = 1;
    transfer_end();
}
static void clear_tex(const p_clear_tex *o) {
    if (!o->tex) return;
    vkr_tex *x = vkr_tex_get(o->tex); if (!x) return;
    if ((o->mask & 0xf) != 0xf) { VKR_RED_ONCE("a texture clear with channel mask %#x is not replayed", o->mask); return; }
    if (vkr_fmt_is_depth(x->fmt)) { VKR_RED_ONCE("ClearTexture of a depth texture is not replayed"); return; }
    uint32_t level = view_level(&o->view, o->has_view), l0 = o->has_view && o->view.set_layers ? o->view.min_layer : 0;
    uint32_t W = lvl(x->t.d.width, level), H = lvl(x->t.d.height, level);
    if (o->r.xoffset || o->r.yoffset || (uint32_t)o->r.width < W || (uint32_t)o->r.height < H) VKR_RED_ONCE("ClearTexture of part of a level clears the whole level");
    VkClearColorValue v;
    if (o->is_uint) memcpy(v.uint32, o->c.u, 16); else v = clear_value(x->fmt, o->c.f);
    int is3d = x->t.d.target == NVN_TEXTURE_TARGET_3D;
    VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, level, 1, is3d ? 0 : l0 + (uint32_t)o->r.zoffset, is3d ? 1 : (uint32_t)(o->r.depth > 0 ? o->r.depth : 1)};
    VkCommandBuffer cb = transfer_begin();
    vkr_tex_use(cb, x, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdClearColorImage(cb, x->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &rg);
    x->gpu_written = 1;
    transfer_end();
}

// ---------- state ops ----------
static void bind_state(const p_bind_state *b) {
    qstate *q = cur();
    switch (b->kind) {
        case 0: { blend_st bs; memcpy(&bs, b->bytes, sizeof bs); q->blend[bs.target & 7] = bs; break; }
        case 1: memcpy(&q->color, b->bytes, sizeof q->color); break;
        case 2: memcpy(&q->chmask, b->bytes, sizeof q->chmask); break;
        case 3: memcpy(&q->ms, b->bytes, sizeof q->ms); break;
        case 4: memcpy(&q->poly, b->bytes, sizeof q->poly); R.dirty |= D_RAST; break;
        case 5: memcpy(&q->ds, b->bytes, sizeof q->ds); R.dirty |= D_DS; break;
        default: VKR_RED_ONCE("state kind %d", b->kind); break;
    }
}
static void set_rt(const p_set_rt *r) {
    vkr_exec_end_pass();
    qstate *q = cur();
    q->rt_n = r->n < 0 ? 0 : r->n > 8 ? 8 : r->n;
    for (int i = 0; i < 8; i++) {
        q->has_col[i] = i < q->rt_n && r->color[i]; if (q->has_col[i]) q->col[i] = *r->color[i];
        q->has_cview[i] = i < q->rt_n && r->has_cview[i]; if (q->has_cview[i]) q->cview[i] = r->cview[i];
    }
    q->has_dep = r->depth != NULL; if (r->depth) q->dep = *r->depth;
    q->has_dview = r->has_dview; if (r->has_dview) q->dview = r->dview;
    for (int i = 0; i < q->rt_n; i++) if (q->has_cview[i] && q->cview[i].set_layers && q->cview[i].nlayers > 1) VKR_RED_ONCE("layered rendering (a target view of %u layers) draws into the first layer", q->cview[i].nlayers);
}
static void bind_handles(uint32_t op, const void *a) {
    qstate *q = cur();
    p_bind_handles t1; const p_bind_handles *b = bind_rec(op, a, &t1);
    uint64_t h[32];
    int n = b->n < 0 ? 0 : b->n > 32 ? 32 : b->n;
    memcpy(h, b->h, 8 * (size_t)n);
    if (b->defer && b->src) memcpy(h, (const void *)(uintptr_t)b->src, 8 * (size_t)n);   // BindTexturesDeferred: the handles as they are at execution (nvn_mtl.m bh_fresh)
    if (b->stage < 0 || b->stage >= NSTAGE || b->first < 0) return;
    int slots = op == OP_BIND_SAMP ? SAMP_SLOTS : op == OP_BIND_IMG ? IMG_SLOTS : TEX_SLOTS;
    for (int i = 0; i < n && b->first + i < slots; i++) {
        uint64_t *dst = op == OP_BIND_SAMP ? &q->samp[b->stage][b->first + i] : op == OP_BIND_IMG ? &q->img[b->stage][b->first + i] : &q->tex[b->stage][b->first + i];
        *dst = h[i];
    }
}
static void bind_buf(uint32_t op, const void *a) {
    qstate *q = cur();
    p_bind_buf t; const p_bind_buf *b = bind_buf_rec(op, a, &t);
    if (b->stage < 0 || b->stage >= NSTAGE || b->index < 0) return;
    if (op == OP_BIND_SSBO) { if (b->index < SSBO_SLOTS) q->ssbo[b->stage][b->index] = (range_t){b->addr, b->size}; return; }
    if (b->index < UBO_SLOTS) q->ubo[b->stage][b->index] = (range_t){b->addr, b->size};
}

// ---------- compute ----------
// DispatchCompute / DispatchComputeIndirect with the bound compute program, outside any render pass. Later commands see its shader writes through a barrier from the compute
// stage (need_barrier 2), unless something else wrote since (then the full one)
static void dispatch(const p_dispatch *d) {
    qstate *q = cur();
    if (!q->cprog) { VKR_RED_ONCE("a dispatch with no compute program bound: skipped"); return; }
    vkr_prog *pg = vkr_prog_get(q->cprog);
    if (!pg) return;
    const vkr_shader *s = pg->sh[VKR_CS];
    if (!s) { VKR_RED_ONCE("a dispatch whose program has no compute shader: skipped"); return; }
    if (!d->ind && (d->x <= 0 || d->y <= 0 || d->z <= 0)) return;
    if (!zero_ready()) return;
    vkr_exec_end_pass();
    VkCommandBuffer cb = vkr_cb();
    barrier_if_needed(cb);
    if (s->nb > 64) { VKR_RED_ONCE("a shader with %d bindings (more than 64): skipped", s->nb); return; }
    dslot *sl = calloc((size_t)s->nb + 1, sizeof *sl); tex_use uses[64]; int nuse = 0;
    if (stage_slots(VKR_CS, s, sl, uses, &nuse, cb, 0) < 0) { free(sl); return; }
    for (int i = 0; i < nuse; i++) vkr_tex_use(cb, uses[i].x, uses[i].layout);
    VkPipeline pipe = vkr_pipe_compute(pg);
    if (!pipe) { free(sl); return; }
    if (pipe != R.cpipe) { vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe); R.cpipe = pipe; }
    if (s->nb) {
        VkDescriptorSet ds = stage_set(VKR_CS, pg, sl, s->nb); int set = vkr_prog_set_of(pg, VKR_CS);
        if (ds && set >= 0) vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pg->layout, (uint32_t)set, 1, &ds, 0, NULL);
    }
    free(sl);
    if (d->ind) {
        void *ib; uint64_t io;
        if (!mtl_addr(d->ind, 12, &ib, &io) || (io & 3)) { VKR_RED_ONCE("an indirect dispatch's group counts at %#llx are in no memory pool (or not 4-byte aligned): skipped", (unsigned long long)d->ind); return; }
        vkCmdDispatchIndirect(cb, (VkBuffer)ib, io);
    } else vkCmdDispatch(cb, (uint32_t)d->x, (uint32_t)d->y, (uint32_t)d->z);
    if (!R.need_barrier) R.need_barrier = 2;
}

// ---------- indirect-count multi-draws ----------
// A small MultiDraw*IndirectCount is recorded as one draw record per possible draw (hle_nvn.c: draw i of max, drawn only while i < the count the GPU reads). The records of one
// call follow each other: from the first (index 0) this joins the run into one vkCmdDraw*IndirectCount of max records, and moves the walk to the run's last record.
// 0 = nothing to draw (a record met out of its run, or no drawIndirectCount on the device)
static int mdi_join(const uint8_t **pp, op_hdr *hh, draw_args *da) {
    if (!g_vk.draw_indirect_count) { VKR_RED_ONCE("indirect-count multi-draws without the drawIndirectCount feature: not drawn"); return 0; }
    const uint8_t *p = *pp; int idx = hh->op == OP_DRAW_IDX;
    int32_t i0 = idx ? draw_idx_rec(p + 8, hh->size, &(p_draw_idx){0})->mdi_i : draw_rec(p + 8, hh->size, &(p_draw){0})->mdi_i;
    if (i0 != 0) { VKR_RED_ONCE("an indirect-count multi-draw record (draw %d) out of its run: not drawn", i0); return 0; }
    uint32_t n = 1; int64_t stride = 0;
    for (;;) {
        const uint8_t *q = p + hh->size; op_hdr h2; memcpy(&h2, q, sizeof h2);
        if (h2.op != hh->op || !h2.size) break;
        uint64_t ind, cnt, ibuf = 0; int32_t i, prim, itype = 0;
        if (idx) { p_draw_idx t; const p_draw_idx *d = draw_idx_rec(q + 8, h2.size, &t); ind = d->ind; cnt = d->mdi_cnt; i = d->mdi_i; prim = d->prim; ibuf = d->ibuf; itype = d->itype; }
        else { p_draw t; const p_draw *d = draw_rec(q + 8, h2.size, &t); ind = d->ind; cnt = d->mdi_cnt; i = d->mdi_i; prim = d->prim; }
        if (cnt != da->cnt || i != (int32_t)n || prim != da->prim || (idx && (ibuf != da->ibuf || itype != da->itype))) break;
        int64_t st = (int64_t)(ind - da->ind) / (int64_t)n;
        if (st <= 0 || st > 0xffffffffll || ind != da->ind + (uint64_t)st * n || (n > 1 && st != stride)) break;
        stride = st; n++; p = q; *hh = h2;
    }
    da->maxd = n; da->stride = (uint32_t)stride;
    *pp = p;
    return 1;
}

// ---------- DrawTexture ----------
// nvnCommandBufferDrawTexture: the source region of a texture (texels) drawn into the destination region of each bound colour target (pixels in the targets' own rows, either
// window origin), as nvn_mtl.m draw_tex does: outside the pass, per target, with the handle's sampler's filter and no blending. Here a blit, which covers the whole destination
// rectangle: a scissor that cuts it or a partial channel mask is not applied (a red line), nor are integer, depth or multisampled targets drawn
static void draw_tex(const p_draw_tex *c) {
    qstate *q = cur();
    if (q->rc_skip) return;
    int x0 = (int)lroundf(c->d.x0), y0 = (int)lroundf(c->d.y0), x1 = (int)lroundf(c->d.x1), y1 = (int)lroundf(c->d.y1);
    if (x0 == x1 || y0 == y1) return;
    vkr_reg_tex rt; int tid = (int)(c->h & 0xfffff), sid = (int)(c->h >> 20 & 0xfff);
    vkr_tex *s = vkr_reg_tex_get(q->tex_base + tid, &rt) ? vkr_tex_get(&rt.copy) : NULL;
    if (!s || s->t.d.target != NVN_TEXTURE_TARGET_2D || vkr_fmt_is_depth(s->fmt) || fmt_int(s->fmt) || s->t.d.samples > 1) {
        VKR_RED_ONCE("DrawTexture: texture handle %#llx has no 2D float / unorm texture: not drawn", (unsigned long long)c->h); return;
    }
    if (q->color.blend_en) VKR_RED_ONCE("DrawTexture with blending on (targets %#x): drawn without it", (unsigned)q->color.blend_en);
    int xs0 = (int)lroundf(c->s.x0), ys0 = (int)lroundf(c->s.y0), xs1 = (int)lroundf(c->s.x1), ys1 = (int)lroundf(c->s.y1);
    VkFilter filt = vkr_sampler_linear(q->samp_base + sid) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    VkCommandBuffer cb = transfer_begin();
    uint32_t level = rt.has_view ? view_level(&rt.view, 1) : 0;
    vkr_tex_use(cb, s, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    for (int k = 0; k < q->rt_n; k++) {
        if (!q->has_col[k]) continue;
        uint32_t wm = q->chmask.mask >> (4 * k) & 0xf; if (!wm) continue;
        vkr_tex *d = vkr_tex_get(&q->col[k]);
        if (!d || d == s || fmt_int(d->fmt) || d->t.d.samples > 1) { VKR_RED_ONCE("DrawTexture: target %d not drawn (integer, multisampled, or the source itself)", k); continue; }
        if (wm != 0xf) VKR_RED_ONCE("DrawTexture with channel mask %#x: every channel is written", wm);
        int full; uint32_t W, H; rt_size(&W, &H); VkRect2D sc = clear_rect(W, H, &full);
        int lx = x0 < x1 ? x0 : x1, hx = x0 < x1 ? x1 : x0, ly = y0 < y1 ? y0 : y1, hy = y0 < y1 ? y1 : y0;
        if (lx < sc.offset.x || ly < sc.offset.y || hx > sc.offset.x + (int)sc.extent.width || hy > sc.offset.y + (int)sc.extent.height) VKR_RED_ONCE("DrawTexture past the scissor: not cut by it");
        uint32_t dl = view_level(&q->cview[k], q->has_cview[k]), dl0 = q->has_cview[k] && q->cview[k].set_layers ? q->cview[k].min_layer : 0;
        vkr_tex_use(cb, d, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageBlit b = {{VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1}, {{xs0, ys0, 0}, {xs1, ys1, 1}}, {VK_IMAGE_ASPECT_COLOR_BIT, dl, dl0, 1}, {{x0, y0, 0}, {x1, y1, 1}}};
        vkCmdBlitImage(cb, s->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, filt);
        d->gpu_written = 1;
    }
    transfer_end();
}

// ---------- the record walk ----------
static void exec_nodev(const uint8_t *p);
void mtl_exec(const uint8_t *p) {
    VKR_PARTIAL("mtl_exec", "record by record: what each opcode does is the opcode table (vkr_op_status)");
    if (!vkr_init()) { exec_nodev(p); return; }
    qstate *q = cur();
    for (;;) {
        op_hdr h; memcpy(&h, p, sizeof h);
        const void *a = p + 8;
        switch (h.op) {
            case OP_END: return;
            case OP_BEGIN: break;
            case OP_JUMP: { const uint8_t *t; memcpy(&t, a, 8); p = t; continue; }
            case OP_CALL: { uint64_t t; memcpy(&t, a, 8); mtl_exec((const uint8_t *)(uintptr_t)t); break; }
            case OP_SIGNAL_EVENT: { volatile uint32_t *val; uint32_t m, v; memcpy(&val, a, 8); memcpy(&m, (const uint8_t *)a + 8, 4); memcpy(&v, (const uint8_t *)a + 12, 4);
                vkr_sub_post_event(val, m, v); break; }
            case OP_REPORT_COUNTER: { uint64_t t, ad; memcpy(&t, a, 8); memcpy(&ad, (const uint8_t *)a + 8, 8);
                int c = counter_kind((uint32_t)t);
                if (c >= 0) { seg_end(qp_of(c)); cur()->ctr_on[c] = 1; rc_note(ad, 0, 0); vkr_sub_post_query(VKR_Q_REPORT, cur()->ctr, c, VK_NULL_HANDLE, 0, ad); }
                else { rc_note(ad, t == NVN_COUNTER_TYPE_TIMESTAMP || t == 0x10 ? 1 : -1, 0); mtl_sub_counter(ad, (uint32_t)t); }
                break; }
            case OP_REPORT_VALUE: { const p_report_value *rv = a; rc_note(rv->addr, 1, rv->value); mtl_sub_report_value(rv->addr, rv->value); break; }
            case OP_RESET_COUNTER: { uint64_t t; memcpy(&t, a, 8); counter_reset((uint32_t)t); break; }
            case OP_RENDER_COND: render_cond(a); break;
            case OP_FENCE_SYNC: { sync_t *s; memcpy(&s, a, 8); s->fence = vkr_fence_next(); s->fenced = 1; break; }   // the fence this submission commits with
            case OP_COPY_B2B: { uint64_t s_, d, n; memcpy(&s_, a, 8); memcpy(&d, (const uint8_t *)a + 8, 8); memcpy(&n, (const uint8_t *)a + 16, 8); vkr_copy_buffer(s_, d, n); break; }
            case OP_UPDATE_UB: { uint64_t d, n; memcpy(&d, a, 8); memcpy(&n, (const uint8_t *)a + 8, 8); update_buffer(d, n, (const uint8_t *)a + 16); break; }
            case OP_CLEAR_BUF: { const p_clear_buf *cb = a; mtl_sub_fill(cb->addr, cb->size, cb->value); break; }
            case OP_COPY_B2T: copy_b2t(a, h.size); break;
            case OP_COPY_T2B: copy_t2b(a, h.size); break;
            case OP_COPY_T2T: copy_t2t(a); break;
            case OP_CLEAR_TEX: clear_tex(a); break;
            case OP_COPY_STRIDE: break;   // older captures only: strides travel with each copy (copy_strides)
            case OP_BARRIER: vkr_exec_end_pass(); R.need_barrier = 1; break;
            case OP_SET_RT: set_rt(a); break;
            case OP_CLEAR_COLOR: clear_color(a); break;
            case OP_CLEAR_DS: clear_ds(a); break;
            case OP_VIEWPORTS: { const p_viewports *b = a;
                if (b->origin) q->origin_ll = b->origin == 1; else q->origin_ll = q->q_origin_ll;
                for (int i = 0; i < b->n && b->first + i < 16; i++) if (b->first + i >= 0) memcpy(q->vp[b->first + i], b->v[i], 16);
                if (b->first + b->n > q->nvp) q->nvp = b->first + b->n > 16 ? 16 : b->first + b->n;
                R.dirty |= D_VP | D_SC | D_RAST; break; }
            case OP_SCISSOR: q->sc = *(const p_scissor *)a; R.dirty |= D_SC; break;
            case OP_DEPTH_RANGE: { const p_depth_range *b = a; q->dr[0] = b->n; q->dr[1] = b->f; R.dirty |= D_VP; break; }
            case OP_DEPTH_CLAMP: q->depth_clamp = ((const p_depth_clamp *)a)->on; if (q->depth_clamp && !g_vk.depth_clamp) VKR_RED_ONCE("depth clamp without the depthClamp feature"); break;
            case OP_DEPTH_BOUNDS: q->dbnd = *(const p_depth_bounds *)a; R.dirty |= D_DBND; break;
            case OP_LINE_WIDTH: q->line_width = ((const p_line_width *)a)->w; R.dirty |= D_RAST; break;
            case OP_BLEND_COLOR: memcpy(q->blend_color, ((const p_blend_color *)a)->rgba, 16); R.dirty |= D_BLENDC; break;
            case OP_PRIM_RESTART: q->restart = *(const p_prim_restart *)a; break;
            case OP_RAST_DISCARD: q->rast_discard = ((const p_rast_discard *)a)->on; R.dirty |= D_RAST; break;
            case OP_POLY_OFFSET: q->po = *(const p_poly_offset *)a; R.dirty |= D_BIAS; break;
            case OP_STENCIL: { const p_stencil *b = a;
                for (int f = 0; f < 2; f++) if (b->face & (1 << f)) {
                    if (b->which == 0) q->st_cmp[f] = (uint32_t)b->value_mask; else if (b->which == 1) q->st_wm[f] = (uint32_t)b->mask; else q->st_ref[f] = (uint32_t)b->ref;
                }
                R.dirty |= D_DS; break; }
            case OP_BIND_PROGRAM: { const p_bind_program *b = a;   // stage bit 0x20: the compute program, kept beside the graphics one (nvn_mtl.m state_bind_program)
                if (b->stages & 0x20) q->cprog = b->prog;
                if (b->stages & 0x1f) q->prog = b->prog;
                break; }
            case OP_DISPATCH: dispatch(a); break;
            case OP_BIND_STATE: bind_state(a); break;
            case OP_BIND_VATTR: { const p_bind_vattr *b = a; for (int i = 0; i < b->n && b->first + i < 16; i++) if (b->first + i >= 0) q->vattr[b->first + i] = b->st[i]; break; }
            case OP_BIND_VSTREAM: { const p_bind_vstream *b = a; for (int i = 0; i < b->n && b->first + i < 16; i++) if (b->first + i >= 0) q->vstream[b->first + i] = b->st[i]; break; }
            case OP_BIND_VBUF: case OP_BIND_VBUF1: { p_bind_vbuf t; const p_bind_vbuf *b = vbuf_rec(h.op, a, &t);
                for (int i = 0; i < b->n && b->first + i < 16; i++) if (b->first + i >= 0) q->vbuf[b->first + i] = (range_t){b->r[i].address, b->r[i].size};
                break; }
            case OP_BIND_UBO: case OP_BIND_UBO_SMALL: case OP_BIND_SSBO: bind_buf(h.op, a); break;
            case OP_BIND_TEX: case OP_BIND_TEX1: case OP_BIND_SAMP: case OP_BIND_IMG: bind_handles(h.op, a); break;
            case OP_SET_TEX_POOL: case OP_SET_SAMP_POOL: { int tex = h.op == OP_SET_TEX_POOL, base = nvn_dpool_base(((const p_set_pool *)a)->pool, tex); if (tex) q->tex_base = base; else q->samp_base = base; break; }
            case OP_DRAW: { p_draw t; const p_draw *d = draw_rec(a, h.size, &t);
                draw_args da = {d->prim, 0, 0, (uint32_t)d->count, (uint32_t)d->first, (uint32_t)d->instances, (uint32_t)d->base_instance, 0, 0, d->ind, d->mdi_cnt, 1, 0};
                if (d->mdi_cnt && !mdi_join(&p, &h, &da)) break;
                draw(&da); break; }
            case OP_DRAW_IDX: { p_draw_idx t; const p_draw_idx *d = draw_idx_rec(a, h.size, &t);
                draw_args da = {d->prim, 1, d->itype, (uint32_t)d->count, 0, (uint32_t)d->instances, (uint32_t)d->base_instance, d->base_vertex, d->ibuf, d->ind, d->mdi_cnt, 1, 0};
                if (d->mdi_cnt && !mdi_join(&p, &h, &da)) break;
                draw(&da); break; }
            case OP_MULTI_DRAW: { const p_multi_draw *m = a;   // a large indirect-count multi-draw, recorded as one range (hle_nvn.c MDI_INLINE)
                if (m->max <= 0 || m->stride <= 0 || m->stride > 0xffffffffll) break;
                draw_args da = {m->prim, m->itype >= 0, m->itype >= 0 ? m->itype : 0, 0, 0, 1, 0, 0, m->ibuf, m->ind, m->cnt, (uint32_t)m->max, (uint32_t)m->stride};
                draw(&da); break; }
            case OP_ALPHA_REF: q->alpha_ref = ((const p_alpha_ref *)a)->ref; break;
            case OP_PUSH_CONST: { const p_push_const *b = a; int g = b->compute != 0;
                if ((size_t)b->offset + b->size > sizeof q->push[0]) { VKR_RED_ONCE("push constants at %u + %u past the group's %zu bytes", b->offset, b->size, sizeof q->push[0]); break; }
                memcpy(q->push[g] + b->offset, b->data, b->size); R.push_ok[g] = 0; break; }
            case OP_PATCH_SIZE: q->patch_n = ((const p_patch_size *)a)->n; break;
            case OP_VP_SWIZZLE: { const p_vp_swizzle *b = a;
                for (int i = 0; i < b->n && b->first + i < 16; i++) if (b->first + i >= 0) memcpy(q->vp_sw[b->first + i], b->sw[i], 4);
                R.dirty |= D_VP; break; }
            case OP_TF_BIND: { const p_tf_bind *b = a;
                if (b->index < 0 || b->index > 3) break;
                if (R.xfb_active) pass_end_raw();   // buffers are bound outside a capture
                q->tf_buf[b->index] = (range_t){b->addr, b->size}; break; }
            case OP_TF_STATE: tf_state(a); break;
            case OP_DRAW_TEX: draw_tex(a); break;
            case OP_WAIT_EVENT: case OP_WAIT_SYNC: VKR_RED_ONCE("op %u reached the replay: the queue (nvn_queue.inc) handles waits before replay", h.op); break;
            default:
                if (h.op < OP_COUNT_ && vkr_op_status[h.op] == VKR_OP_TODO) VKR_LOG("[RED] [vk] op %u is not replayed on Vulkan yet (VULKAN.md)", h.op);
                else if (h.op >= OP_COUNT_) VKR_LOG("[RED] [vk] op %u is not a record this replay knows", h.op);
                break;
        }
        if (!h.size) { VKR_RED_ONCE("a record of size 0 (op %u): the walk stops", h.op); return; }
        p += h.size;
    }
}
// No Vulkan device: nothing is drawn, but what the guest waits for still happens (events, syncs), at once
static void exec_nodev(const uint8_t *p) {
    VKR_RED_ONCE("there is no Vulkan device: command buffers only signal their events and syncs");
    for (;;) {
        op_hdr h; memcpy(&h, p, sizeof h);
        const void *a = p + 8;
        switch (h.op) {
            case OP_END: return;
            case OP_JUMP: { const uint8_t *t; memcpy(&t, a, 8); p = t; continue; }
            case OP_CALL: { uint64_t t; memcpy(&t, a, 8); exec_nodev((const uint8_t *)(uintptr_t)t); break; }
            case OP_SIGNAL_EVENT: { volatile uint32_t *val; uint32_t m, v; memcpy(&val, a, 8); memcpy(&m, (const uint8_t *)a + 8, 4); memcpy(&v, (const uint8_t *)a + 12, 4);
                if (m == 1) atomic_fetch_add((_Atomic uint32_t *)val, v); else atomic_store((_Atomic uint32_t *)val, v); break; }
            case OP_FENCE_SYNC: { sync_t *s; memcpy(&s, a, 8); s->fence = mtl_last_fence() + 1; s->fenced = 1; break; }
            default: break;
        }
        if (!h.size) return;
        p += h.size;
    }
}

// ---------- the interface's state calls ----------
void mtl_exec_rest(const uint64_t *handles, int n) { (void)handles; (void)n; VKR_NOOP("mtl_exec_rest", "no pass lookahead across handles yet"); }
void mtl_prepare(void) { VKR_NOOP("mtl_prepare", "no pipeline prewarm on Vulkan yet"); }
void mtl_queue_activate(uint64_t serial) {
    qstate *q = queue_state(serial);
    if (q != S && R.open) vkr_exec_end_pass();
    if (q != S) R.dirty = D_ALL;
    S = q;
}
void mtl_queue_forget(uint64_t serial) {
    for (qstate **p = &g_queues; *p; p = &(*p)->next) if ((*p)->serial == serial) {
        qstate *q = *p; *p = q->next;
        if (S == q) { if (R.open) vkr_exec_end_pass(); S = NULL; }
        vkr_defer_free(q->ctr);   // after every submission in flight, which may still report the queue's counters
        free(q); return;
    }
}
void mtl_set_origin_lower_left(int on) { g_dev_origin_ll = on != 0; }
void mtl_set_queue_origin_lower_left(int on) { qstate *q = cur(); q->q_origin_ll = on != 0; }
void mtl_set_depth_zero(int on) { g_depth_zero = on != 0; }
void mtl_device_reset_depth(void) { g_depth_zero = 0; }
