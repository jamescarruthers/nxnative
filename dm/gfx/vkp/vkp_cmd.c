// Command pools and command buffers. A guest command buffer is a dispatchable handle of the layer's (vkp_cmd) around the driver's; its pool (wrapped too) owns the wrappers, so a
// pool's destruction frees them as the driver frees its command buffers. Recording goes straight to the driver: each vkCmd* unwraps the command buffer and passes the rest.
// VK_EXT_extended_dynamic_state's commands are core on the shared device (Vulkan 1.3) and go to the core ones.
#include "vkp.h"
#include <alloca.h>

// ---------- pools ----------
VKPB(vkCreateCommandPool, OWN, VkResult, VkDevice d, const VkCommandPoolCreateInfo *ci, const VkAllocationCallbacks *a, VkCommandPool *out) {
    (void)d; (void)a;
    vkp_cmdpool *p = calloc(1, sizeof *p);
    if (!p) return VK_ERROR_OUT_OF_HOST_MEMORY;
    VkCommandPoolCreateInfo c = *ci; c.queueFamilyIndex = g_vk.qfam;   // the console's one family is the shared queue's
    VkResult r = VP.vkCreateCommandPool(g_vk.dev, &c, NULL, &p->h);
    if (r) { free(p); return r; }
    pthread_mutex_init(&p->mu, NULL);
    *out = (VkCommandPool)(void *)p;
    return VK_SUCCESS;
}
static void cb_unlink(vkp_cmdpool *p, vkp_cmd *c) {
    if (c->prev) c->prev->next = c->next; else p->cbs = c->next;
    if (c->next) c->next->prev = c->prev;
}
VKP(vkDestroyCommandPool, OWN, void, VkDevice d, VkCommandPool pool, const VkAllocationCallbacks *a) {
    (void)d; (void)a;
    vkp_cmdpool *p = (vkp_cmdpool *)(void *)pool;
    if (!p) return;
    VP.vkDestroyCommandPool(g_vk.dev, p->h, NULL);
    for (vkp_cmd *c = p->cbs, *n; c; c = n) { n = c->next; free(c); }
    pthread_mutex_destroy(&p->mu);
    free(p);
}
VKP(vkResetCommandPool, PASS, VkResult, VkDevice d, VkCommandPool pool, VkCommandPoolResetFlags f) { (void)d; return VP.vkResetCommandPool(g_vk.dev, VKP_POOL(pool), f); }
VKP(vkAllocateCommandBuffers, OWN, VkResult, VkDevice d, const VkCommandBufferAllocateInfo *ai, VkCommandBuffer *out) {
    (void)d;
    vkp_cmdpool *p = (vkp_cmdpool *)(void *)ai->commandPool;
    uint32_t n = ai->commandBufferCount;
    VkCommandBuffer *h = alloca((n ? n : 1) * sizeof *h);
    VkCommandBufferAllocateInfo a = *ai; a.commandPool = p->h;
    VkResult r = VP.vkAllocateCommandBuffers(g_vk.dev, &a, h);
    if (r) { for (uint32_t i = 0; i < n; i++) out[i] = VK_NULL_HANDLE; return r; }
    pthread_mutex_lock(&p->mu);
    for (uint32_t i = 0; i < n; i++) {
        vkp_cmd *c = calloc(1, sizeof *c);
        if (!c) {   // undo: the driver's buffers and the wrappers made so far
            pthread_mutex_unlock(&p->mu);
            VP.vkFreeCommandBuffers(g_vk.dev, p->h, n, h);
            pthread_mutex_lock(&p->mu);
            for (uint32_t j = 0; j < i; j++) { cb_unlink(p, (vkp_cmd *)(void *)out[j]); free((void *)out[j]); out[j] = VK_NULL_HANDLE; }
            pthread_mutex_unlock(&p->mu);
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        c->h = h[i]; c->pool = p; c->next = p->cbs; if (p->cbs) p->cbs->prev = c; p->cbs = c;
        out[i] = (VkCommandBuffer)(void *)c;
    }
    pthread_mutex_unlock(&p->mu);
    return VK_SUCCESS;
}
VKP(vkFreeCommandBuffers, OWN, void, VkDevice d, VkCommandPool pool, uint32_t n, const VkCommandBuffer *cbs) {
    (void)d;
    vkp_cmdpool *p = (vkp_cmdpool *)(void *)pool;
    VkCommandBuffer *h = alloca((n ? n : 1) * sizeof *h);
    uint32_t k = 0;
    for (uint32_t i = 0; i < n; i++) if (cbs[i]) h[k++] = VKP_CB(cbs[i]);
    if (k) VP.vkFreeCommandBuffers(g_vk.dev, p->h, k, h);
    pthread_mutex_lock(&p->mu);
    for (uint32_t i = 0; i < n; i++) if (cbs[i]) { vkp_cmd *c = (vkp_cmd *)(void *)cbs[i]; cb_unlink(p, c); free(c); }
    pthread_mutex_unlock(&p->mu);
}
VKP(vkBeginCommandBuffer, PASS, VkResult, VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi) { return VP.vkBeginCommandBuffer(VKP_CB(cb), bi); }
VKP(vkEndCommandBuffer, PASS, VkResult, VkCommandBuffer cb) { return VP.vkEndCommandBuffer(VKP_CB(cb)); }
VKP(vkResetCommandBuffer, PASS, VkResult, VkCommandBuffer cb, VkCommandBufferResetFlags f) { return VP.vkResetCommandBuffer(VKP_CB(cb), f); }

// ---------- recording ----------
VKP(vkCmdBeginRenderPass, PASS, void, VkCommandBuffer cb, const VkRenderPassBeginInfo *bi, VkSubpassContents c) { VP.vkCmdBeginRenderPass(VKP_CB(cb), bi, c); }
VKP(vkCmdNextSubpass, PASS, void, VkCommandBuffer cb, VkSubpassContents c) { VP.vkCmdNextSubpass(VKP_CB(cb), c); }
VKP(vkCmdEndRenderPass, PASS, void, VkCommandBuffer cb) { VP.vkCmdEndRenderPass(VKP_CB(cb)); }
VKP(vkCmdBindPipeline, PASS, void, VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p) { VP.vkCmdBindPipeline(VKP_CB(cb), bp, p); }
VKP(vkCmdBindDescriptorSets, PASS, void, VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t first, uint32_t n, const VkDescriptorSet *s, uint32_t nd, const uint32_t *dyn) {
    VP.vkCmdBindDescriptorSets(VKP_CB(cb), bp, l, first, n, s, nd, dyn);
}
VKP(vkCmdPushDescriptorSetKHR, TODO, void, VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t set, uint32_t n, const VkWriteDescriptorSet *w) {
    (void)cb; (void)bp; (void)l; (void)set; (void)n; (void)w; vkp_todo("vkCmdPushDescriptorSetKHR", "VK_KHR_push_descriptor is not offered (the shared device does not enable it)");
}
VKP(vkCmdPushDescriptorSetWithTemplateKHR, TODO, void, VkCommandBuffer cb, VkDescriptorUpdateTemplate t, VkPipelineLayout l, uint32_t set, const void *data) {
    (void)cb; (void)t; (void)l; (void)set; (void)data; vkp_todo("vkCmdPushDescriptorSetWithTemplateKHR", "VK_KHR_push_descriptor is not offered (the shared device does not enable it)");
}
VKP(vkCmdPushConstants, PASS, void, VkCommandBuffer cb, VkPipelineLayout l, VkShaderStageFlags st, uint32_t off, uint32_t size, const void *v) { VP.vkCmdPushConstants(VKP_CB(cb), l, st, off, size, v); }
VKP(vkCmdBindVertexBuffers, PASS, void, VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer *b, const VkDeviceSize *off) { VP.vkCmdBindVertexBuffers(VKP_CB(cb), first, n, b, off); }
VKP(vkCmdBindVertexBuffers2EXT, PASS, void, VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer *b, const VkDeviceSize *off, const VkDeviceSize *size, const VkDeviceSize *stride) {
    VP.vkCmdBindVertexBuffers2(VKP_CB(cb), first, n, b, off, size, stride);
}
VKP(vkCmdBindIndexBuffer, PASS, void, VkCommandBuffer cb, VkBuffer b, VkDeviceSize off, VkIndexType t) { VP.vkCmdBindIndexBuffer(VKP_CB(cb), b, off, t); }

// dynamic state
VKP(vkCmdSetViewport, PASS, void, VkCommandBuffer cb, uint32_t first, uint32_t n, const VkViewport *v) { VP.vkCmdSetViewport(VKP_CB(cb), first, n, v); }
VKP(vkCmdSetScissor, PASS, void, VkCommandBuffer cb, uint32_t first, uint32_t n, const VkRect2D *r) { VP.vkCmdSetScissor(VKP_CB(cb), first, n, r); }
VKP(vkCmdSetViewportWithCountEXT, PASS, void, VkCommandBuffer cb, uint32_t n, const VkViewport *v) { VP.vkCmdSetViewportWithCount(VKP_CB(cb), n, v); }
VKP(vkCmdSetScissorWithCountEXT, PASS, void, VkCommandBuffer cb, uint32_t n, const VkRect2D *r) { VP.vkCmdSetScissorWithCount(VKP_CB(cb), n, r); }
VKP(vkCmdSetCullModeEXT, PASS, void, VkCommandBuffer cb, VkCullModeFlags m) { VP.vkCmdSetCullMode(VKP_CB(cb), m); }
VKP(vkCmdSetFrontFaceEXT, PASS, void, VkCommandBuffer cb, VkFrontFace f) { VP.vkCmdSetFrontFace(VKP_CB(cb), f); }
VKP(vkCmdSetPrimitiveTopologyEXT, PASS, void, VkCommandBuffer cb, VkPrimitiveTopology t) { VP.vkCmdSetPrimitiveTopology(VKP_CB(cb), t); }
VKP(vkCmdSetDepthTestEnableEXT, PASS, void, VkCommandBuffer cb, VkBool32 e) { VP.vkCmdSetDepthTestEnable(VKP_CB(cb), e); }
VKP(vkCmdSetDepthWriteEnableEXT, PASS, void, VkCommandBuffer cb, VkBool32 e) { VP.vkCmdSetDepthWriteEnable(VKP_CB(cb), e); }
VKP(vkCmdSetDepthCompareOpEXT, PASS, void, VkCommandBuffer cb, VkCompareOp op) { VP.vkCmdSetDepthCompareOp(VKP_CB(cb), op); }
VKP(vkCmdSetDepthBoundsTestEnableEXT, PASS, void, VkCommandBuffer cb, VkBool32 e) { VP.vkCmdSetDepthBoundsTestEnable(VKP_CB(cb), e); }
VKP(vkCmdSetStencilTestEnableEXT, PASS, void, VkCommandBuffer cb, VkBool32 e) { VP.vkCmdSetStencilTestEnable(VKP_CB(cb), e); }
VKP(vkCmdSetStencilOpEXT, PASS, void, VkCommandBuffer cb, VkStencilFaceFlags f, VkStencilOp fail, VkStencilOp pass, VkStencilOp dfail, VkCompareOp cmp) {
    VP.vkCmdSetStencilOp(VKP_CB(cb), f, fail, pass, dfail, cmp);
}
VKP(vkCmdSetBlendConstants, PASS, void, VkCommandBuffer cb, const float c[4]) { VP.vkCmdSetBlendConstants(VKP_CB(cb), c); }
VKP(vkCmdSetDepthBias, PASS, void, VkCommandBuffer cb, float k, float clamp, float slope) { VP.vkCmdSetDepthBias(VKP_CB(cb), k, clamp, slope); }
VKP(vkCmdSetLineWidth, PASS, void, VkCommandBuffer cb, float w) { VP.vkCmdSetLineWidth(VKP_CB(cb), w); }
VKP(vkCmdSetDepthBounds, PASS, void, VkCommandBuffer cb, float lo, float hi) { VP.vkCmdSetDepthBounds(VKP_CB(cb), lo, hi); }
VKP(vkCmdSetDeviceMask, PASS, void, VkCommandBuffer cb, uint32_t m) { VP.vkCmdSetDeviceMask(VKP_CB(cb), m); }
VKP(vkCmdSetStencilCompareMask, PASS, void, VkCommandBuffer cb, VkStencilFaceFlags f, uint32_t m) { VP.vkCmdSetStencilCompareMask(VKP_CB(cb), f, m); }
VKP(vkCmdSetStencilWriteMask, PASS, void, VkCommandBuffer cb, VkStencilFaceFlags f, uint32_t m) { VP.vkCmdSetStencilWriteMask(VKP_CB(cb), f, m); }
VKP(vkCmdSetStencilReference, PASS, void, VkCommandBuffer cb, VkStencilFaceFlags f, uint32_t r) { VP.vkCmdSetStencilReference(VKP_CB(cb), f, r); }

// draws and dispatches
VKP(vkCmdDraw, PASS, void, VkCommandBuffer cb, uint32_t nv, uint32_t ni, uint32_t fv, uint32_t fi) { VP.vkCmdDraw(VKP_CB(cb), nv, ni, fv, fi); }
VKP(vkCmdDrawIndexed, PASS, void, VkCommandBuffer cb, uint32_t n, uint32_t ni, uint32_t first, int32_t voff, uint32_t fi) { VP.vkCmdDrawIndexed(VKP_CB(cb), n, ni, first, voff, fi); }
VKP(vkCmdDrawIndirect, PASS, void, VkCommandBuffer cb, VkBuffer b, VkDeviceSize off, uint32_t n, uint32_t stride) { VP.vkCmdDrawIndirect(VKP_CB(cb), b, off, n, stride); }
VKP(vkCmdDrawIndexedIndirect, PASS, void, VkCommandBuffer cb, VkBuffer b, VkDeviceSize off, uint32_t n, uint32_t stride) { VP.vkCmdDrawIndexedIndirect(VKP_CB(cb), b, off, n, stride); }
VKP(vkCmdDispatch, PASS, void, VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z) { VP.vkCmdDispatch(VKP_CB(cb), x, y, z); }
VKP(vkCmdDispatchIndirect, PASS, void, VkCommandBuffer cb, VkBuffer b, VkDeviceSize off) { VP.vkCmdDispatchIndirect(VKP_CB(cb), b, off); }
VKP(vkCmdDispatchBase, PASS, void, VkCommandBuffer cb, uint32_t bx, uint32_t by, uint32_t bz, uint32_t x, uint32_t y, uint32_t z) { VP.vkCmdDispatchBase(VKP_CB(cb), bx, by, bz, x, y, z); }

// transfers and clears
VKP(vkCmdCopyBuffer, PASS, void, VkCommandBuffer cb, VkBuffer s, VkBuffer d, uint32_t n, const VkBufferCopy *r) { VP.vkCmdCopyBuffer(VKP_CB(cb), s, d, n, r); }
VKP(vkCmdCopyImage, PASS, void, VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageCopy *r) { VP.vkCmdCopyImage(VKP_CB(cb), s, sl, d, dl, n, r); }
VKP(vkCmdCopyBufferToImage, PASS, void, VkCommandBuffer cb, VkBuffer s, VkImage d, VkImageLayout dl, uint32_t n, const VkBufferImageCopy *r) { VP.vkCmdCopyBufferToImage(VKP_CB(cb), s, d, dl, n, r); }
VKP(vkCmdCopyImageToBuffer, PASS, void, VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkBuffer d, uint32_t n, const VkBufferImageCopy *r) { VP.vkCmdCopyImageToBuffer(VKP_CB(cb), s, sl, d, n, r); }
VKP(vkCmdBlitImage, PASS, void, VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageBlit *r, VkFilter f) { VP.vkCmdBlitImage(VKP_CB(cb), s, sl, d, dl, n, r, f); }
VKP(vkCmdResolveImage, PASS, void, VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageResolve *r) { VP.vkCmdResolveImage(VKP_CB(cb), s, sl, d, dl, n, r); }
VKP(vkCmdFillBuffer, PASS, void, VkCommandBuffer cb, VkBuffer b, VkDeviceSize off, VkDeviceSize size, uint32_t v) { VP.vkCmdFillBuffer(VKP_CB(cb), b, off, size, v); }
VKP(vkCmdUpdateBuffer, PASS, void, VkCommandBuffer cb, VkBuffer b, VkDeviceSize off, VkDeviceSize size, const void *data) { VP.vkCmdUpdateBuffer(VKP_CB(cb), b, off, size, data); }
VKP(vkCmdClearAttachments, PASS, void, VkCommandBuffer cb, uint32_t na, const VkClearAttachment *a, uint32_t nr, const VkClearRect *r) { VP.vkCmdClearAttachments(VKP_CB(cb), na, a, nr, r); }
VKP(vkCmdClearColorImage, PASS, void, VkCommandBuffer cb, VkImage i, VkImageLayout l, const VkClearColorValue *c, uint32_t n, const VkImageSubresourceRange *r) { VP.vkCmdClearColorImage(VKP_CB(cb), i, l, c, n, r); }
VKP(vkCmdClearDepthStencilImage, PASS, void, VkCommandBuffer cb, VkImage i, VkImageLayout l, const VkClearDepthStencilValue *c, uint32_t n, const VkImageSubresourceRange *r) {
    VP.vkCmdClearDepthStencilImage(VKP_CB(cb), i, l, c, n, r);
}

// synchronization and queries
VKP(vkCmdPipelineBarrier, PASS, void, VkCommandBuffer cb, VkPipelineStageFlags src, VkPipelineStageFlags dst, VkDependencyFlags f, uint32_t nm, const VkMemoryBarrier *m,
    uint32_t nb, const VkBufferMemoryBarrier *b, uint32_t ni, const VkImageMemoryBarrier *im) {
    VP.vkCmdPipelineBarrier(VKP_CB(cb), src, dst, f, nm, m, nb, b, ni, im);
}
VKP(vkCmdPipelineBarrier2, PASS, void, VkCommandBuffer cb, const VkDependencyInfo *di) { VP.vkCmdPipelineBarrier2(VKP_CB(cb), di); }
VKP(vkCmdSetEvent, PASS, void, VkCommandBuffer cb, VkEvent e, VkPipelineStageFlags st) { VP.vkCmdSetEvent(VKP_CB(cb), e, st); }
VKP(vkCmdResetEvent, PASS, void, VkCommandBuffer cb, VkEvent e, VkPipelineStageFlags st) { VP.vkCmdResetEvent(VKP_CB(cb), e, st); }
VKP(vkCmdWaitEvents, PASS, void, VkCommandBuffer cb, uint32_t n, const VkEvent *e, VkPipelineStageFlags src, VkPipelineStageFlags dst, uint32_t nm, const VkMemoryBarrier *m,
    uint32_t nb, const VkBufferMemoryBarrier *b, uint32_t ni, const VkImageMemoryBarrier *im) {
    VP.vkCmdWaitEvents(VKP_CB(cb), n, e, src, dst, nm, m, nb, b, ni, im);
}
VKP(vkCmdResetQueryPool, PASS, void, VkCommandBuffer cb, VkQueryPool p, uint32_t first, uint32_t n) { VP.vkCmdResetQueryPool(VKP_CB(cb), p, first, n); }
VKP(vkCmdBeginQuery, PASS, void, VkCommandBuffer cb, VkQueryPool p, uint32_t q, VkQueryControlFlags f) { VP.vkCmdBeginQuery(VKP_CB(cb), p, q, f); }
VKP(vkCmdEndQuery, PASS, void, VkCommandBuffer cb, VkQueryPool p, uint32_t q) { VP.vkCmdEndQuery(VKP_CB(cb), p, q); }
VKP(vkCmdWriteTimestamp, PASS, void, VkCommandBuffer cb, VkPipelineStageFlagBits st, VkQueryPool p, uint32_t q) { VP.vkCmdWriteTimestamp(VKP_CB(cb), st, p, q); }
VKP(vkCmdCopyQueryPoolResults, PASS, void, VkCommandBuffer cb, VkQueryPool p, uint32_t first, uint32_t n, VkBuffer b, VkDeviceSize off, VkDeviceSize stride, VkQueryResultFlags f) {
    VP.vkCmdCopyQueryPoolResults(VKP_CB(cb), p, first, n, b, off, stride, f);
}
VKP(vkCmdExecuteCommands, PASS, void, VkCommandBuffer cb, uint32_t n, const VkCommandBuffer *cbs) {
    VkCommandBuffer *h = alloca((n ? n : 1) * sizeof *h);
    for (uint32_t i = 0; i < n; i++) h[i] = VKP_CB(cbs[i]);
    VP.vkCmdExecuteCommands(VKP_CB(cb), n, h);
}
