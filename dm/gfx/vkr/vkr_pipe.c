// Graphics pipelines. Vulkan 1.3's dynamic state (core since the extended dynamic state extensions) keeps out of the key what NVN changes most between draws: viewports and scissors
// with their counts, cull mode, front face, the topology within its class, every depth and stencil test setting, depth bias, primitive restart, rasterizer discard, blend constants,
// line width and vertex strides. The key holds the rest: the program, the attachments' formats and sample count, the vertex attribute layout, per-target blend and write mask,
// polygon mode, depth clamp, logic op and the depth mode (negativeOneToOne, or the shaders' GL depth constant on a device without VK_EXT_depth_clip_control).
#include "vkr.h"
#include "../nvn/dmsh_vk_abi.h"
#include <stdlib.h>
#include <string.h>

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

VkPipeline vkr_pipe_get(const vkr_pipe_key *k, vkr_prog *prog) {
    uint64_t h = hash_key(k);
    pipe_node **b = &g_pipes[h % 1024];
    for (pipe_node *n = *b; n; n = n->next) if (!memcmp(&n->k, k, sizeof *k)) return n->p;
    VkPipelineShaderStageCreateInfo st[VKR_STAGES]; uint32_t nst = 0;
    VkBool32 depth_gl = VK_TRUE;
    VkSpecializationMapEntry me = {DMSH_VK_SPEC_DEPTH_GL, 0, sizeof(VkBool32)};
    VkSpecializationInfo spec = {1, &me, sizeof depth_gl, &depth_gl};
    for (int s = 0; s < VKR_STAGES; s++) {
        vkr_shader *sh = prog->sh[s]; if (!sh) continue;
        // the GL depth rewrite goes to the last stage before the rasterizer (the vertex stage here: geometry and tessellation are not replayed yet)
        int want_spec = k->depth_gl && !k->depth_dcc && s == 0 && sh->depth_spec;
        st[nst++] = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, sh->vk_stage, sh->mod, "main", want_spec ? &spec : NULL};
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
    VkGraphicsPipelineCreateInfo ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &ri, 0, nst, st, &vi, &ia, NULL, &vp, &rs, &ms, &ds, &cb, &dy, prog->layout, VK_NULL_HANDLE, 0, VK_NULL_HANDLE, -1};
    VkPipeline p = VK_NULL_HANDLE;
    VkResult r = vkCreateGraphicsPipelines(g_vk.dev, VK_NULL_HANDLE, 1, &ci, NULL, &p);
    if (r) { VKR_LOG("[RED] [vk] program %llu: vkCreateGraphicsPipelines %d", (unsigned long long)k->prog, r); p = VK_NULL_HANDLE; }
    pipe_node *n = calloc(1, sizeof *n); n->k = *k; n->p = p; n->next = *b; *b = n;
    return p;
}
