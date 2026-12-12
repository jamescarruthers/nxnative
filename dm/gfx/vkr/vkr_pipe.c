// Graphics pipelines. Vulkan 1.3's dynamic state (core since the extended dynamic state extensions) keeps out of the key what NVN changes most between draws: viewports and scissors
// with their counts, cull mode, front face, the topology within its class, every depth and stencil test setting, depth bias, primitive restart, rasterizer discard, blend constants,
// line width and vertex strides. The key holds the rest: the program, the attachments' formats and sample count, the vertex attribute layout, per-target blend and write mask,
// polygon mode, depth clamp, logic op, the depth mode (negativeOneToOne, or the shaders' GL depth constant on a device without VK_EXT_depth_clip_control), the alpha test's
// function (the pixel shader's DMSH_VK_SPEC_ALPHA_FUNC; its reference is a push constant) and a patch's control points (tessellation).
#include "vkr.h"
#include "../nvn/dmsh_vk_abi.h"
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <errno.h>

typedef struct pipe_node { vkr_pipe_key k; VkPipeline p; struct pipe_node *next; } pipe_node;
static pipe_node *g_pipes[1024];
static uint64_t hash_key(const vkr_pipe_key *k) {
    const uint8_t *p = (const uint8_t *)k; uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < sizeof *k; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}
static const VkDynamicState k_dyn[] = {
    VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT, VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
    VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE,
    VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
    VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE, VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE,
    VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE, VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_LINE_WIDTH, VK_DYNAMIC_STATE_DEPTH_BOUNDS,
    VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE,
};
static const VkPrimitiveTopology k_class_topo[4] = {VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_PRIMITIVE_TOPOLOGY_PATCH_LIST};

// ---------- the pipeline cache on disk ----------
// One VkPipelineCache for every pipeline, read at the first pipeline and written by mtl_arch_save (the host calls it when the game goes to the background and at quit), so
// pipelines a run built are not compiled again at the next. Its folder is the one the Metal replay keeps its pipeline archive in (nvn_mtl.m pso4_init_once): DM_PSO_ARCHIVE
// (off: no cache), else pso_archive/ beside the per-device list pso_user.tsv (DM_PSO_USER, else the parent of DM_SAVE). The file is vk-<vendor>-<device>.cache, written whole
// to a temporary name and renamed into place; one whose header names another device, driver build (pipelineCacheUUID) or format is not given to the driver.
static VkPipelineCache g_cache; static int g_cache_tried; static pthread_mutex_t g_cache_mu = PTHREAD_MUTEX_INITIALIZER;   // the cache's making and its writes
static char g_cache_path[1200];
static size_t g_cache_loaded; static _Atomic uint64_t g_cache_new, g_cache_saved_bytes;
static int cache_dir(char *out, size_t n) {
    const char *e = getenv("DM_PSO_ARCHIVE"), *u = getenv("DM_PSO_USER"), *save = getenv("DM_SAVE");
    if (e && !strcmp(e, "off")) return 0;
    if (e && *e) { snprintf(out, n, "%s", e); return 1; }
    char base[1024];
    if (u && *u) snprintf(base, sizeof base, "%s", u);
    else if (save && *save) snprintf(base, sizeof base, "%s", save);
    else return 0;
    char *slash = strrchr(base, '/');   // the parent of pso_user.tsv (or of the save folder, where pso_user.tsv goes)
    if (slash) *slash = 0; else snprintf(base, sizeof base, ".");
    snprintf(out, n, "%s/pso_archive", base);
    return 1;
}
static int header_ok(const uint8_t *d, size_t n) {
    if (n < 32) return 0;
    uint32_t hs, ver, ven, dev; memcpy(&hs, d, 4); memcpy(&ver, d + 4, 4); memcpy(&ven, d + 8, 4); memcpy(&dev, d + 12, 4);
    return hs >= 32 && ver == VK_PIPELINE_CACHE_HEADER_VERSION_ONE && ven == g_vk.props.vendorID && dev == g_vk.props.deviceID && !memcmp(d + 16, g_vk.props.pipelineCacheUUID, VK_UUID_SIZE);
}
static VkPipelineCache cache_make(void);
static VkPipelineCache cache_get(void) {
    if (g_cache_tried) return g_cache;
    pthread_mutex_lock(&g_cache_mu);
    VkPipelineCache c = g_cache_tried ? g_cache : cache_make();
    g_cache_tried = 1;
    pthread_mutex_unlock(&g_cache_mu);
    return c;
}
static VkPipelineCache cache_make(void) {
    char dir[1024]; void *data = NULL; size_t n = 0;
    if (cache_dir(dir, sizeof dir)) {
        snprintf(g_cache_path, sizeof g_cache_path, "%s/vk-%04x-%08x.cache", dir, g_vk.props.vendorID, g_vk.props.deviceID);
        FILE *f = fopen(g_cache_path, "rb");
        if (f) {
            fseek(f, 0, SEEK_END); long len = ftell(f); fseek(f, 0, SEEK_SET);
            if (len > 0 && len < (256l << 20) && (data = malloc((size_t)len)) && fread(data, 1, (size_t)len, f) == (size_t)len) n = (size_t)len;
            fclose(f);
            if (n && !header_ok(data, n)) { VKR_LOG("[vk] pipeline cache %s is of another device or driver build: not read (it is replaced at the next save)", g_cache_path); n = 0; }
        }
    }
    VkPipelineCacheCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, NULL, 0, n, n ? data : NULL};
    VkResult r = vkCreatePipelineCache(g_vk.dev, &ci, NULL, &g_cache);
    if (r && n) { ci.initialDataSize = 0; ci.pInitialData = NULL; n = 0; r = vkCreatePipelineCache(g_vk.dev, &ci, NULL, &g_cache); }   // the driver refused the data: an empty cache
    free(data);
    if (r) { VKR_LOG("[RED] [vk] vkCreatePipelineCache: %d (pipelines are not cached)", r); g_cache = VK_NULL_HANDLE; return g_cache; }
    g_cache_loaded = n;
    VKR_LOG("[vk] pipeline cache: %s (%zu bytes read)", g_cache_path[0] ? g_cache_path : "in memory only (no DM_PSO_ARCHIVE, DM_PSO_USER or DM_SAVE)", n);
    return g_cache;
}
// The cache written to its file when pipelines were added since the last write. wait_ms: no waiting is needed (the write is synchronous); ending: the process ends next
void mtl_arch_save(int wait_ms, int ending) {
    (void)wait_ms; (void)ending;
    pthread_mutex_lock(&g_cache_mu);
    if (!g_cache || !g_cache_path[0] || !atomic_load(&g_cache_new)) { pthread_mutex_unlock(&g_cache_mu); return; }
    uint64_t added = atomic_exchange(&g_cache_new, 0);
    size_t n = 0;
    void *d = NULL;
    if (vkGetPipelineCacheData(g_vk.dev, g_cache, &n, NULL) || !n || !(d = malloc(n)) || vkGetPipelineCacheData(g_vk.dev, g_cache, &n, d)) {
        free(d); atomic_fetch_add(&g_cache_new, added); pthread_mutex_unlock(&g_cache_mu); return;
    }
    char dir[1024]; snprintf(dir, sizeof dir, "%s", g_cache_path);
    char *slash = strrchr(dir, '/'); if (slash) { *slash = 0; mkdir(dir, 0755); }
    char tmp[1300]; snprintf(tmp, sizeof tmp, "%s.tmp", g_cache_path);
    FILE *f = fopen(tmp, "wb"); int ok = f && fwrite(d, 1, n, f) == n;
    if (f && fclose(f)) ok = 0;
    if (ok && rename(tmp, g_cache_path)) ok = 0;
    if (!ok) { unlink(tmp); VKR_LOG("[RED] [vk] pipeline cache %s could not be written: %s", g_cache_path, strerror(errno)); atomic_fetch_add(&g_cache_new, added); }
    else { atomic_store(&g_cache_saved_bytes, n); VKR_LOG("[vk] pipeline cache %s written: %zu bytes (%llu pipelines new)", g_cache_path, n, (unsigned long long)added); }
    free(d);
    pthread_mutex_unlock(&g_cache_mu);
}
// Tests: bytes read at the start, bytes of the last write, pipelines made since the last write
void vkr_test_pipe_cache(uint64_t *loaded, uint64_t *saved, uint64_t *unsaved) { *loaded = g_cache_loaded; *saved = atomic_load(&g_cache_saved_bytes); *unsaved = atomic_load(&g_cache_new); }

VkPipeline vkr_pipe_get(const vkr_pipe_key *k, vkr_prog *prog) {
    uint64_t h = hash_key(k);
    pipe_node **b = &g_pipes[h % 1024];
    for (pipe_node *n = *b; n; n = n->next) if (!memcmp(&n->k, k, sizeof *k)) return n->p;
    VkPipelineShaderStageCreateInfo st[VKR_STAGES]; uint32_t nst = 0;
    VkBool32 depth_gl = VK_TRUE; uint32_t alpha_func = k->alpha_func;
    VkSpecializationMapEntry me = {DMSH_VK_SPEC_DEPTH_GL, 0, sizeof(VkBool32)}, ma = {DMSH_VK_SPEC_ALPHA_FUNC, 0, sizeof(uint32_t)};
    VkSpecializationInfo spec = {1, &me, sizeof depth_gl, &depth_gl}, aspec = {1, &ma, sizeof alpha_func, &alpha_func};
    int last = prog->sh[2] ? 2 : prog->sh[4] ? 4 : 0;   // the last stage before the rasterizer: geometry, else domain, else vertex
    for (int s = 0; s < VKR_STAGES; s++) {
        vkr_shader *sh = prog->sh[s]; if (!sh) continue;
        // the GL depth rewrite goes to the last stage before the rasterizer; the alpha test's function to the pixel shader (its default, 8, is "always")
        int want_spec = k->depth_gl && !k->depth_dcc && s == last && sh->depth_spec;
        const VkSpecializationInfo *si = want_spec ? &spec : s == 1 && sh->alpha_spec && k->alpha_func != 8 ? &aspec : NULL;
        if (s == 1 && !sh->alpha_spec && k->alpha_func != 8) VKR_RED_ONCE("shader %s: no alpha test in the module (an older Vulkan output): the alpha test is not applied", sh->key);
        st[nst++] = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, sh->vk_stage, s == 4 && prog->ds_mod ? prog->ds_mod : sh->mod, "main", si};
    }
    VkVertexInputBindingDescription vb[16]; uint32_t nvb = 0;
    for (uint32_t i = 0; i < 16; i++) if (k->vbind_mask >> i & 1) {
        vb[nvb++] = (VkVertexInputBindingDescription){i, 0, k->vdiv[i] ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
        if (k->vdiv[i] > 1) VKR_RED_ONCE("vertex stream divisor %u is drawn as 1 (VK_EXT_vertex_attribute_divisor is not used yet)", k->vdiv[i]);
    }
    VkVertexInputAttributeDescription va[16];
    for (uint32_t i = 0; i < k->vin_n; i++) va[i] = (VkVertexInputAttributeDescription){k->vin[i].loc, k->vin[i].binding, k->vin[i].fmt, k->vin[i].off};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, NULL, 0, nvb, vb, k->vin_n, va};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0, k_class_topo[k->topo_class & 3], VK_FALSE};
    VkPipelineViewportDepthClipControlCreateInfoEXT dcc = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT, NULL, k->depth_gl ? VK_TRUE : VK_FALSE};
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, k->depth_dcc ? &dcc : NULL, 0, 0, NULL, 0, NULL};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, NULL, 0, k->depth_clamp && g_vk.depth_clamp, VK_FALSE,
        (VkPolygonMode)k->poly_mode, VK_CULL_MODE_NONE, VK_FRONT_FACE_COUNTER_CLOCKWISE, VK_FALSE, 0, 0, 0, 1.0f};
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0, (VkSampleCountFlagBits)(k->samples ? k->samples : 1), VK_FALSE, 0, NULL, k->alpha_to_coverage, VK_FALSE};
    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba[8];
    for (uint32_t i = 0; i < k->ncolor; i++) {
        uint32_t w = k->blend[i][0];
        cba[i] = (VkPipelineColorBlendAttachmentState){w & 1, (VkBlendFactor)(w >> 1 & 31), (VkBlendFactor)(w >> 6 & 31), (VkBlendOp)(w >> 21 & 7),
                                                       (VkBlendFactor)(w >> 11 & 31), (VkBlendFactor)(w >> 16 & 31), (VkBlendOp)(w >> 24 & 7), k->blend[i][1]};
    }
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, k->logic_en && g_vk.logic_op, (VkLogicOp)k->logic_op, k->ncolor, cba, {0, 0, 0, 0}};
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, sizeof k_dyn / sizeof *k_dyn, k_dyn};
    VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, NULL, 0, k->ncolor, k->color, k->depth, k->stencil};
    // tessellation: the patch's control points (SetPatchSize) and GL's lower-left domain origin, which the windings of NVN's control sections are written for
    VkPipelineTessellationDomainOriginStateCreateInfo dor = {VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_DOMAIN_ORIGIN_STATE_CREATE_INFO, NULL, VK_TESSELLATION_DOMAIN_ORIGIN_LOWER_LEFT};
    VkPipelineTessellationStateCreateInfo ts = {VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO, &dor, 0, k->patch_cp ? k->patch_cp : 1};
    int tess = prog->sh[3] && prog->sh[4];
    VkGraphicsPipelineCreateInfo ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &ri, 0, nst, st, &vi, &ia, tess ? &ts : NULL, &vp, &rs, &ms, &ds, &cb, &dy, prog->layout, VK_NULL_HANDLE, 0, VK_NULL_HANDLE, -1};
    VkPipeline p = VK_NULL_HANDLE;
    VkResult r = vkCreateGraphicsPipelines(g_vk.dev, cache_get(), 1, &ci, NULL, &p);
    if (!r) atomic_fetch_add(&g_cache_new, 1);
    if (r) { VKR_LOG("[RED] [vk] program %llu: vkCreateGraphicsPipelines %d", (unsigned long long)k->prog, r); p = VK_NULL_HANDLE; }
    pipe_node *n = calloc(1, sizeof *n); n->k = *k; n->p = p; n->next = *b; *b = n;
    return p;
}

// A compute program has one pipeline (no state of the draw goes into it)
VkPipeline vkr_pipe_compute(vkr_prog *p) {
    if (p->cpipe || p->cpipe_tried) return p->cpipe;
    p->cpipe_tried = 1;
    const vkr_shader *sh = p->sh[VKR_CS];
    if (!sh) return VK_NULL_HANDLE;
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, sh->mod, "main", NULL}, p->layout, VK_NULL_HANDLE, -1};
    VkResult r = vkCreateComputePipelines(g_vk.dev, cache_get(), 1, &ci, NULL, &p->cpipe);
    if (r) { VKR_LOG("[RED] [vk] program %llu: vkCreateComputePipelines %d", (unsigned long long)p->serial, r); p->cpipe = VK_NULL_HANDLE; }
    else atomic_fetch_add(&g_cache_new, 1);
    return p->cpipe;
}
