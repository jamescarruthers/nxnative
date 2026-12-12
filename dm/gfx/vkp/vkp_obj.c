// The device's objects the driver makes as the guest describes them: views, samplers, descriptors, layouts, render passes, framebuffers, shader modules, pipeline caches and
// pipelines. The guest's structures go to the driver unchanged (its handles are the driver's, so nothing in them needs translating); the guest's allocation callbacks are dropped.
#include "vkp.h"

#define VKP_CREATE(Obj, CI, H)                                                                                         \
    VKPB(vkCreate##Obj, PASS, VkResult, VkDevice d, const CI *ci, const VkAllocationCallbacks *a, H *out) {            \
        (void)d; (void)a; return VP.vkCreate##Obj(g_vk.dev, ci, NULL, out);                                            \
    }                                                                                                                  \
    VKP(vkDestroy##Obj, PASS, void, VkDevice d, H h, const VkAllocationCallbacks *a) { (void)d; (void)a; VP.vkDestroy##Obj(g_vk.dev, h, NULL); }
// (vkp_coverage.py reads the expansions below by name: VKP_CREATE(Obj) registers vkCreateObj and vkDestroyObj, both PASS)
VKP_CREATE(BufferView, VkBufferViewCreateInfo, VkBufferView)
VKP_CREATE(ImageView, VkImageViewCreateInfo, VkImageView)
VKP_CREATE(Sampler, VkSamplerCreateInfo, VkSampler)
VKP_CREATE(DescriptorSetLayout, VkDescriptorSetLayoutCreateInfo, VkDescriptorSetLayout)
VKP_CREATE(DescriptorPool, VkDescriptorPoolCreateInfo, VkDescriptorPool)
VKP_CREATE(PipelineLayout, VkPipelineLayoutCreateInfo, VkPipelineLayout)
VKP_CREATE(RenderPass, VkRenderPassCreateInfo, VkRenderPass)
VKP_CREATE(Framebuffer, VkFramebufferCreateInfo, VkFramebuffer)
VKP_CREATE(ShaderModule, VkShaderModuleCreateInfo, VkShaderModule)

// ---------- descriptor sets ----------
VKP(vkResetDescriptorPool, PASS, VkResult, VkDevice d, VkDescriptorPool p, VkDescriptorPoolResetFlags f) { (void)d; return VP.vkResetDescriptorPool(g_vk.dev, p, f); }
VKPB(vkAllocateDescriptorSets, PASS, VkResult, VkDevice d, const VkDescriptorSetAllocateInfo *ai, VkDescriptorSet *out) { (void)d; return VP.vkAllocateDescriptorSets(g_vk.dev, ai, out); }
VKP(vkFreeDescriptorSets, PASS, VkResult, VkDevice d, VkDescriptorPool p, uint32_t n, const VkDescriptorSet *s) { (void)d; return VP.vkFreeDescriptorSets(g_vk.dev, p, n, s); }
VKP(vkUpdateDescriptorSets, PASS, void, VkDevice d, uint32_t nw, const VkWriteDescriptorSet *w, uint32_t nc, const VkCopyDescriptorSet *c) {
    (void)d; VP.vkUpdateDescriptorSets(g_vk.dev, nw, w, nc, c);
}
VKP_WHY(vkCreateDescriptorUpdateTemplate, "push-descriptor templates are refused (VK_KHR_push_descriptor is not on the shared device)")
VKPB(vkCreateDescriptorUpdateTemplate, PARTIAL, VkResult, VkDevice d, const VkDescriptorUpdateTemplateCreateInfo *ci, const VkAllocationCallbacks *a, VkDescriptorUpdateTemplate *out) {
    (void)d; (void)a;
    if (ci->templateType == VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS_KHR) { VKP_RED_ONCE("a push-descriptor update template: not supported"); return VK_ERROR_FEATURE_NOT_PRESENT; }
    return VP.vkCreateDescriptorUpdateTemplate(g_vk.dev, ci, NULL, out);
}
VKP(vkDestroyDescriptorUpdateTemplate, PASS, void, VkDevice d, VkDescriptorUpdateTemplate t, const VkAllocationCallbacks *a) { (void)d; (void)a; VP.vkDestroyDescriptorUpdateTemplate(g_vk.dev, t, NULL); }
VKP(vkUpdateDescriptorSetWithTemplate, PASS, void, VkDevice d, VkDescriptorSet s, VkDescriptorUpdateTemplate t, const void *data) {
    (void)d; VP.vkUpdateDescriptorSetWithTemplate(g_vk.dev, s, t, data);
}

// ---------- pipeline caches ----------
// A cache the guest saved on the console (or from another device) carries that driver's header: it is dropped rather than handed to this driver (a driver must ignore a
// foreign header, but not every one does). The data the guest reads back is this driver's, so a cache it saved here comes back whole.
static int cache_ours(const void *data, size_t n) {
    VkPipelineCacheHeaderVersionOne h;
    if (n < sizeof h) return 0;
    memcpy(&h, data, sizeof h);
    return h.headerVersion == VK_PIPELINE_CACHE_HEADER_VERSION_ONE && h.vendorID == g_vk.props.vendorID && h.deviceID == g_vk.props.deviceID &&
           !memcmp(h.pipelineCacheUUID, g_vk.props.pipelineCacheUUID, VK_UUID_SIZE);
}
VKPB(vkCreatePipelineCache, OWN, VkResult, VkDevice d, const VkPipelineCacheCreateInfo *ci, const VkAllocationCallbacks *a, VkPipelineCache *out) {
    (void)d; (void)a;
    VkPipelineCacheCreateInfo c = *ci;
    if (c.initialDataSize && !cache_ours(c.pInitialData, c.initialDataSize)) {
        VKP_OLOG("pipeline cache: %zu bytes from another device dropped", c.initialDataSize);
        c.initialDataSize = 0; c.pInitialData = NULL;
    }
    return VP.vkCreatePipelineCache(g_vk.dev, &c, NULL, out);
}
VKP(vkDestroyPipelineCache, PASS, void, VkDevice d, VkPipelineCache c, const VkAllocationCallbacks *a) { (void)d; (void)a; VP.vkDestroyPipelineCache(g_vk.dev, c, NULL); }
VKPB(vkGetPipelineCacheData, PASS, VkResult, VkDevice d, VkPipelineCache c, size_t *n, void *data) { (void)d; return VP.vkGetPipelineCacheData(g_vk.dev, c, n, data); }
VKPB(vkMergePipelineCaches, PASS, VkResult, VkDevice d, VkPipelineCache dst, uint32_t n, const VkPipelineCache *src) { (void)d; return VP.vkMergePipelineCaches(g_vk.dev, dst, n, src); }

// ---------- pipelines ----------
VKPB(vkCreateGraphicsPipelines, PASS, VkResult, VkDevice d, VkPipelineCache c, uint32_t n, const VkGraphicsPipelineCreateInfo *ci, const VkAllocationCallbacks *a, VkPipeline *out) {
    (void)d; (void)a;
    VkResult r = VP.vkCreateGraphicsPipelines(g_vk.dev, c, n, ci, NULL, out);
    if (r < 0) vkr_log("[RED] [vkp] vkCreateGraphicsPipelines: %d", r);
    return r;
}
VKPB(vkCreateComputePipelines, PASS, VkResult, VkDevice d, VkPipelineCache c, uint32_t n, const VkComputePipelineCreateInfo *ci, const VkAllocationCallbacks *a, VkPipeline *out) {
    (void)d; (void)a;
    VkResult r = VP.vkCreateComputePipelines(g_vk.dev, c, n, ci, NULL, out);
    if (r < 0) vkr_log("[RED] [vkp] vkCreateComputePipelines: %d", r);
    return r;
}
VKP(vkDestroyPipeline, PASS, void, VkDevice d, VkPipeline p, const VkAllocationCallbacks *a) { (void)d; (void)a; VP.vkDestroyPipeline(g_vk.dev, p, NULL); }
