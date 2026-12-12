// Guest Vulkan's pass-through layer (dm/gfx/vkp) driven as a game drives it, on whatever Vulkan driver the machine has (Mesa's lavapipe here): the test is the "guest". It
// finds vkGetInstanceProcAddr in the host's import table (the swhle section, as the loader resolves a game's imports) and reaches every other entry point through it, then:
//   1. the device the guest is told about: Vulkan 1.1, a Tegra X1's identity, the console's three memory types, one queue family of 16 queues, the extensions
//   2. memory the guest maps: below 2^39, the same pointer each time, the backing DM_VK_POOL asked for; a buffer copy between buffers in that memory, seen by the CPU after the
//      fence (and a CPU write made while the copy runs, to bytes the copy does not touch, kept)
//   3. a render pass: a triangle from a vertex buffer in guest memory, coloured from a uniform buffer through a descriptor set, in a device-local image, read back
//   4. an optimal image bound to host-visible guest memory (the layer gives it memory of its own): cleared, read back
//   5. compute: a storage buffer in guest memory, doubled by a dispatch
//   6. events, a timestamp query, a pipeline cache given another device's data, a TODO entry point (an error, no crash), the lookup's KHR fallback
//   7. the console's window: a VI surface and its swapchain; a present with no window (the offscreen screen), then with a window (a headless surface as the front end's, read
//      back from the replay's swapchain image); an acquire with every image held
// Run once per backing (Makefile.linux check: DM_VK_POOL=import, then copy), and under the validation layer when it is installed (its messages fail the check there).
// Expected values are worked out by hand from the scene.
// Usage: t_vk_pass
#define VK_NO_PROTOTYPES   // the guest's entry points are the layer's, reached through vkGetInstanceProcAddr; nothing here links the loader's
#include <vulkan/vulkan_core.h>
#include <vulkan/vulkan_vi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#include "vkp_spv.h"   // the fixtures (linux/vkp/*.vert, *.frag, *.comp), compiled by glslangValidator: tri_vert, tri_frag, twice_comp

// the layer's and the replay's test hooks
const char *vkp_test_mem_backing(VkDeviceMemory mem);
int vkp_screen(uint8_t **rgba, uint32_t *w, uint32_t *h, uint64_t *count);
int vkr_test_surface_headless(int width, int height);
void vkr_test_present_readback(int on);
void vkr_front_surface_lost(void);
void vkr_test_swapchain(uint32_t *w, uint32_t *h, uint64_t *presents, uint64_t *made, uint64_t *dropped);
int dm_opmode(void) { return 0; }   // handheld: the VI surface is 1280x720 (hle_vi.c on the host)

static int g_fail, g_n;
#define EXPECT(name, want, got) do { long long w_ = (long long)(want), g_ = (long long)(got); g_n++;                 \
    printf("%-58s expected %-12lld got %-12lld %s\n", name, w_, g_, w_ == g_ ? "ok" : "FAIL"); if (w_ != g_) g_fail++; } while (0)
#define EXPECT_RGBA(name, want, got) do { uint32_t w_ = (want), g_ = (got); g_n++;                                     \
    printf("%-58s expected %08x     got %08x     %s\n", name, w_, g_, w_ == g_ ? "ok" : "FAIL"); if (w_ != g_) g_fail++; } while (0)
#define CHECK(x) do { VkResult r_ = (x); if (r_) { printf("FAIL %s: %d\n", #x, r_); exit(1); } } while (0)

typedef struct { const char *name; void *fn; } ent;
static PFN_vkGetInstanceProcAddr gipa;
static VkInstance inst; static VkDevice dev; static VkPhysicalDevice pd; static VkQueue queue;
#define F(name) static PFN_##name name;
#define FNS(X) X(vkEnumerateInstanceVersion) X(vkCreateInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceMemoryProperties) \
    X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkEnumerateDeviceExtensionProperties) X(vkCreateDevice) X(vkGetDeviceQueue) X(vkGetDeviceProcAddr) \
    X(vkAllocateMemory) X(vkFreeMemory) X(vkMapMemory) X(vkUnmapMemory) X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) \
    X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) X(vkCreateImageView) X(vkDestroyImageView) \
    X(vkCreateRenderPass) X(vkDestroyRenderPass) X(vkCreateFramebuffer) X(vkDestroyFramebuffer) X(vkCreateShaderModule) X(vkDestroyShaderModule) \
    X(vkCreateDescriptorSetLayout) X(vkDestroyDescriptorSetLayout) X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout) X(vkCreateDescriptorPool) X(vkDestroyDescriptorPool) \
    X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkCreateGraphicsPipelines) X(vkCreateComputePipelines) X(vkDestroyPipeline) \
    X(vkCreatePipelineCache) X(vkDestroyPipelineCache) X(vkGetPipelineCacheData) \
    X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkAllocateCommandBuffers) X(vkFreeCommandBuffers) X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkResetCommandBuffer) \
    X(vkCmdBeginRenderPass) X(vkCmdEndRenderPass) X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) X(vkCmdBindVertexBuffers) X(vkCmdSetViewport) X(vkCmdSetScissor) \
    X(vkCmdDraw) X(vkCmdDispatch) X(vkCmdCopyBuffer) X(vkCmdCopyImageToBuffer) X(vkCmdClearColorImage) X(vkCmdPipelineBarrier) X(vkCmdWriteTimestamp) X(vkCmdResetQueryPool) \
    X(vkCreateFence) X(vkDestroyFence) X(vkWaitForFences) X(vkResetFences) X(vkCreateSemaphore) X(vkDestroySemaphore) X(vkCreateEvent) X(vkDestroyEvent) X(vkSetEvent) \
    X(vkGetEventStatus) X(vkCreateQueryPool) X(vkDestroyQueryPool) X(vkGetQueryPoolResults) X(vkQueueSubmit) X(vkQueueWaitIdle) X(vkDeviceWaitIdle) X(vkQueueBindSparse) \
    X(vkCreateViSurfaceNN) X(vkDestroySurfaceKHR) X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) X(vkGetPhysicalDeviceSurfaceFormatsKHR) X(vkCreateSwapchainKHR) \
    X(vkDestroySwapchainKHR) X(vkGetSwapchainImagesKHR) X(vkAcquireNextImageKHR) X(vkQueuePresentKHR) X(vkDestroyDevice) X(vkDestroyInstance)
FNS(F)

// The guest's import of vkGetInstanceProcAddr: the host's import table by name (hle.h swhle)
static void *import(const char *name) {
    unsigned long sz = 0;
    const ent *e = (const ent *)getsectiondata(&_mh_execute_header, "__DATA", "swhle", &sz);
    for (unsigned long i = 0; e && i < sz / sizeof *e; i++) if (!strcmp(e[i].name, name)) return e[i].fn;
    return NULL;
}

static uint32_t g_types;   // the guest's memory type count
static VkDeviceMemory alloc_mem(VkDeviceSize size, uint32_t type) {
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, size, type};
    VkDeviceMemory m; CHECK(vkAllocateMemory(dev, &ai, NULL, &m)); return m;
}
static VkBuffer make_buffer(VkDeviceSize size, VkBufferUsageFlags usage, VkDeviceMemory mem, VkDeviceSize off) {
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size, usage, VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    VkBuffer b; CHECK(vkCreateBuffer(dev, &bi, NULL, &b));
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev, b, &mr);
    if (!(mr.memoryTypeBits & 2)) { printf("FAIL buffer cannot live in memory type 1 (bits %x)\n", mr.memoryTypeBits); exit(1); }
    CHECK(vkBindBufferMemory(dev, b, mem, off));
    return b;
}
static VkCommandPool g_pool;
static VkCommandBuffer cmd_begin(void) {
    VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, g_pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cb; CHECK(vkAllocateCommandBuffers(dev, &ai, &cb));
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
    CHECK(vkBeginCommandBuffer(cb, &bi));
    return cb;
}
// End, submit with a fence; wait (wait = 0: the caller waits for the returned fence)
static VkFence cmd_submit(VkCommandBuffer cb, int wait) {
    CHECK(vkEndCommandBuffer(cb));
    VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence f; CHECK(vkCreateFence(dev, &fi, NULL, &f));
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
    CHECK(vkQueueSubmit(queue, 1, &si, f));
    if (wait) { CHECK(vkWaitForFences(dev, 1, &f, VK_TRUE, UINT64_MAX)); vkDestroyFence(dev, f, NULL); vkFreeCommandBuffers(dev, g_pool, 1, &cb); return VK_NULL_HANDLE; }
    return f;
}
static void barrier(VkCommandBuffer cb) {   // every write before visible to everything after (the test's own conservative barrier)
    VkMemoryBarrier b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &b, 0, NULL, 0, NULL);
}
static void img_barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, from, to,
                              VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}
static VkShaderModule shader(const uint32_t *code, size_t n) {
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, n, code};
    VkShaderModule m; CHECK(vkCreateShaderModule(dev, &ci, NULL, &m)); return m;
}
static uint32_t px(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }   // RGBA as 0xRRGGBBAA

// ---------- 1. the device ----------
static void t_device(void) {
    uint32_t v = 0; CHECK(vkEnumerateInstanceVersion(&v));
    EXPECT("instance version 1.1", VK_API_VERSION_1_1, v);
    const char *ext[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_NN_VI_SURFACE_EXTENSION_NAME};
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "t_vk_pass", 1, NULL, 0, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ci = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 2, ext};
    CHECK(vkCreateInstance(&ci, NULL, &inst));
    EXPECT("instance: a dispatchable handle (loader word zero)", 0, *(void **)inst);
    uint32_t n = 0; CHECK(vkEnumeratePhysicalDevices(inst, &n, NULL));
    EXPECT("one physical device", 1, n);
    CHECK(vkEnumeratePhysicalDevices(inst, &n, &pd));
    VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(pd, &p);
    EXPECT("vendor: NVIDIA", 0x10de, p.vendorID);
    EXPECT("device: Tegra X1", 0x92ba, p.deviceID);
    EXPECT("device API version 1.1", VK_API_VERSION_1_1, p.apiVersion);
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    g_types = mp.memoryTypeCount;
    EXPECT("memory types: the console's three", 3, mp.memoryTypeCount);
    EXPECT("memory type 1: device-local, host-visible, coherent", 7, mp.memoryTypes[1].propertyFlags);
    EXPECT("memory type 2: and cached", 15, mp.memoryTypes[2].propertyFlags);
    uint32_t nq = 0; vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, NULL);
    VkQueueFamilyProperties qf; nq = 1; vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, &qf);
    EXPECT("one queue family", 1, nq);
    EXPECT("16 queues", 16, qf.queueCount);
    uint32_t ne = 0; CHECK(vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, NULL));
    VkExtensionProperties *ep = calloc(ne, sizeof *ep); CHECK(vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, ep));
    int sc = 0; for (uint32_t i = 0; i < ne; i++) sc |= !strcmp(ep[i].extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    free(ep);
    EXPECT("device extension VK_KHR_swapchain", 1, sc);
    float prio[2] = {1, 1};
    VkDeviceQueueCreateInfo qi = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 2, prio};
    const char *dext[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    VkDeviceCreateInfo di = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qi, 0, NULL, 1, dext, NULL};
    CHECK(vkCreateDevice(pd, &di, NULL, &dev));
    VkQueue q1; vkGetDeviceQueue(dev, 0, 0, &queue); vkGetDeviceQueue(dev, 0, 1, &q1);
    EXPECT("two queues are two handles", 1, queue != q1);
    VkCommandPoolCreateInfo pi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0};
    CHECK(vkCreateCommandPool(dev, &pi, NULL, &g_pool));
}

// ---------- 2. guest memory ----------
static void t_memory(const char *mode) {
    enum { N = 65536 };
    VkDeviceMemory m = alloc_mem(N, 1);
    uint8_t *p = NULL, *p2 = NULL;
    CHECK(vkMapMemory(dev, m, 0, VK_WHOLE_SIZE, 0, (void **)&p));
    EXPECT("mapped memory below 2^39 (a Switch address)", 1, p && (uintptr_t)p + N <= (1ull << 39));
    vkUnmapMemory(dev, m);
    CHECK(vkMapMemory(dev, m, 4096, VK_WHOLE_SIZE, 0, (void **)&p2));
    EXPECT("mapped again at an offset: the same pages", 1, p2 == p + 4096);
    const char *want = !strcmp(mode, "copy") ? "copy" : "import";
    EXPECT("backing as DM_VK_POOL asks", 1, !strcmp(vkp_test_mem_backing(m), want));
    printf("  backing %s\n", vkp_test_mem_backing(m));
    VkDeviceMemory d0 = alloc_mem(N, 0);
    EXPECT("device-local memory: the driver's own", 1, !strcmp(vkp_test_mem_backing(d0), "direct"));
    vkFreeMemory(dev, d0, NULL);
    // a copy from the first half to the third quarter, while the CPU writes the last quarter
    for (int i = 0; i < N / 2; i++) p[i] = (uint8_t)(i * 7 + 3);
    const VkBufferUsageFlags xfer = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer src = make_buffer(N / 2, xfer, m, 0), dst = make_buffer(N / 2, xfer, m, N / 2);
    VkCommandBuffer cb = cmd_begin();
    VkBufferCopy c = {0, 0, N / 4};
    vkCmdCopyBuffer(cb, src, dst, 1, &c);
    VkFence f = cmd_submit(cb, 0);
    for (int i = 3 * N / 4; i < N; i++) p[i] = 0xab;
    CHECK(vkWaitForFences(dev, 1, &f, VK_TRUE, UINT64_MAX));
    int bad = 0; for (int i = 0; i < N / 4; i++) bad += p[N / 2 + i] != (uint8_t)(i * 7 + 3);
    EXPECT("buffer copy seen by the CPU after the fence (bytes wrong)", 0, bad);
    bad = 0; for (int i = 3 * N / 4; i < N; i++) bad += p[i] != 0xab;
    EXPECT("CPU writes made meanwhile kept (bytes lost)", 0, bad);
    // and again: the second copy reads what the CPU wrote over the first copy's bytes since
    for (int i = 0; i < 16; i++) p[N / 2 + i] = (uint8_t)(200 + i);
    CHECK(vkResetFences(dev, 1, &f));
    vkResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    CHECK(vkBeginCommandBuffer(cb, &bi));
    vkCmdCopyBuffer(cb, dst, src, 1, &(VkBufferCopy){0, 0, 16});   // the third quarter's first 16 bytes back to the start
    CHECK(vkEndCommandBuffer(cb));
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
    CHECK(vkQueueSubmit(queue, 1, &si, f));
    CHECK(vkWaitForFences(dev, 1, &f, VK_TRUE, UINT64_MAX));
    bad = 0; for (int i = 0; i < 16; i++) bad += p[i] != (uint8_t)(200 + i);
    EXPECT("a CPU write between submissions reaches the GPU (bytes wrong)", 0, bad);
    vkDestroyFence(dev, f, NULL); vkFreeCommandBuffers(dev, g_pool, 1, &cb);
    vkDestroyBuffer(dev, src, NULL); vkDestroyBuffer(dev, dst, NULL);
    vkUnmapMemory(dev, m); vkFreeMemory(dev, m, NULL);
}

// ---------- 3. a render pass ----------
enum { W = 64, H = 64 };
static VkRenderPass g_rp; static VkPipeline g_pipe; static VkPipelineLayout g_pl; static VkDescriptorSetLayout g_dsl; static VkDescriptorPool g_dp;
static void make_pipeline(VkFormat fmt) {
    VkAttachmentDescription at = {0, fmt, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                  VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL};
    VkAttachmentReference ar = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sp = {0, VK_PIPELINE_BIND_POINT_GRAPHICS, 0, NULL, 1, &ar, NULL, NULL, 0, NULL};
    VkSubpassDependency dep = {0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, 0};
    VkRenderPassCreateInfo rci = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, NULL, 0, 1, &at, 1, &sp, 1, &dep};
    CHECK(vkCreateRenderPass(dev, &rci, NULL, &g_rp));
    VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo dci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 1, &b};
    CHECK(vkCreateDescriptorSetLayout(dev, &dci, NULL, &g_dsl));
    VkPipelineLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &g_dsl, 0, NULL};
    CHECK(vkCreatePipelineLayout(dev, &lci, NULL, &g_pl));
    VkShaderModule vs = shader(tri_vert, sizeof tri_vert), fs = shader(tri_frag, sizeof tri_frag);
    VkPipelineShaderStageCreateInfo st[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", NULL},
                                             {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", NULL}};
    VkVertexInputBindingDescription vb = {0, 8, VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription va = {0, 0, VK_FORMAT_R32G32_SFLOAT, 0};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, NULL, 0, 1, &vb, 1, &va};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, NULL, 1, NULL};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, NULL, 0, VK_FALSE, VK_FALSE, VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE,
                                                 VK_FRONT_FACE_COUNTER_CLOCKWISE, VK_FALSE, 0, 0, 0, 1};
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0, VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {VK_FALSE, 0, 0, 0, 0, 0, 0, 0xf};
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, VK_FALSE, 0, 1, &cba};
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, 2, dyn};
    VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, NULL, 0, 2, st, &vi, &ia, NULL, &vp, &rs, &ms, NULL, &cb, &ds, g_pl, g_rp, 0, VK_NULL_HANDLE, -1};
    CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gi, NULL, &g_pipe));
    vkDestroyShaderModule(dev, vs, NULL); vkDestroyShaderModule(dev, fs, NULL);
    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 4};
    VkDescriptorPoolCreateInfo pci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 4, 1, &ps};
    CHECK(vkCreateDescriptorPool(dev, &pci, NULL, &g_dp));
}
static void t_render(void) {
    make_pipeline(VK_FORMAT_R8G8B8A8_UNORM);
    VkImageCreateInfo ii = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, {W, H, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
                            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage img; CHECK(vkCreateImage(dev, &ii, NULL, &img));
    VkMemoryRequirements mr; vkGetImageMemoryRequirements(dev, img, &mr);
    EXPECT("an optimal image may live in device-local memory", 1, mr.memoryTypeBits & 1);
    VkDeviceMemory im = alloc_mem(mr.size, 0); CHECK(vkBindImageMemory(dev, img, im, 0));
    VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, img, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, {0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkImageView view; CHECK(vkCreateImageView(dev, &vci, NULL, &view));
    VkFramebufferCreateInfo fci = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, NULL, 0, g_rp, 1, &view, W, H, 1};
    VkFramebuffer fb; CHECK(vkCreateFramebuffer(dev, &fci, NULL, &fb));
    // guest memory: vertices at 0, the uniform at 256, the readback at 4096
    VkDeviceMemory m = alloc_mem(65536, 1); uint8_t *p; CHECK(vkMapMemory(dev, m, 0, VK_WHOLE_SIZE, 0, (void **)&p));
    float tri[6] = {-1, -1, 1, -1, -1, 1};   // the top-left half (Vulkan's y points down)
    float col[4] = {0, 1, 0, 1};             // green
    memcpy(p, tri, sizeof tri); memcpy(p + 256, col, sizeof col);
    VkBuffer vb = make_buffer(sizeof tri, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, m, 0), ub = make_buffer(16, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, m, 256);
    VkBuffer rb = make_buffer(W * H * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, m, 4096);
    VkDescriptorSetAllocateInfo dai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, g_dp, 1, &g_dsl};
    VkDescriptorSet set; CHECK(vkAllocateDescriptorSets(dev, &dai, &set));
    VkDescriptorBufferInfo dbi = {ub, 0, 16};
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, NULL, &dbi, NULL};
    vkUpdateDescriptorSets(dev, 1, &w, 0, NULL);
    VkCommandBuffer cb = cmd_begin();
    VkClearValue clear = {.color = {{1, 0, 0, 1}}};   // red
    VkRenderPassBeginInfo rbi = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, NULL, g_rp, fb, {{0, 0}, {W, H}}, 1, &clear};
    vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_pipe);
    VkViewport v = {0, 0, W, H, 0, 1}; VkRect2D s = {{0, 0}, {W, H}};
    vkCmdSetViewport(cb, 0, 1, &v); vkCmdSetScissor(cb, 0, 1, &s);
    VkDeviceSize off = 0; vkCmdBindVertexBuffers(cb, 0, 1, &vb, &off);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_pl, 0, 1, &set, 0, NULL);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRenderPass(cb);
    VkBufferImageCopy c = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, H, 1}};
    vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb, 1, &c);
    barrier(cb);
    cmd_submit(cb, 1);
    const uint8_t *r = p + 4096;
    EXPECT_RGBA("triangle: (8,8) is the uniform's green", 0x00ff00ff, px(r + (8 * W + 8) * 4));
    EXPECT_RGBA("triangle: (56,56) is the clear's red", 0xff0000ff, px(r + (56 * W + 56) * 4));
    vkDestroyBuffer(dev, vb, NULL); vkDestroyBuffer(dev, ub, NULL); vkDestroyBuffer(dev, rb, NULL);
    vkDestroyFramebuffer(dev, fb, NULL); vkDestroyImageView(dev, view, NULL); vkDestroyImage(dev, img, NULL);
    vkFreeMemory(dev, im, NULL); vkUnmapMemory(dev, m); vkFreeMemory(dev, m, NULL);
}

// ---------- 4. an optimal image in host-visible guest memory ----------
static void t_image_in_guest_memory(void) {
    VkImageCreateInfo ii = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, {16, 16, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
                            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage img; CHECK(vkCreateImage(dev, &ii, NULL, &img));
    VkMemoryRequirements mr; vkGetImageMemoryRequirements(dev, img, &mr);
    EXPECT("an optimal image may be bound to host-visible memory (type 1)", 2, mr.memoryTypeBits & 2);
    VkDeviceMemory m = alloc_mem(65536, 1); uint8_t *p; CHECK(vkMapMemory(dev, m, 0, VK_WHOLE_SIZE, 0, (void **)&p));
    VkDeviceSize at = (mr.size + mr.alignment - 1) / mr.alignment * mr.alignment;   // the image at 0, the readback after it
    CHECK(vkBindImageMemory(dev, img, m, 0));
    VkBuffer rb = make_buffer(16 * 16 * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, m, (at + 255) & ~255ull);
    VkCommandBuffer cb = cmd_begin();
    img_barrier(cb, img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkClearColorValue blue = {{0, 0, 1, 1}}; VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &blue, 1, &all);
    img_barrier(cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy c = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {16, 16, 1}};
    vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb, 1, &c);
    barrier(cb);
    cmd_submit(cb, 1);
    EXPECT_RGBA("image in guest memory: cleared blue", 0x0000ffff, px(p + ((at + 255) & ~255ull) + (5 * 16 + 9) * 4));
    vkDestroyBuffer(dev, rb, NULL); vkDestroyImage(dev, img, NULL);
    vkUnmapMemory(dev, m); vkFreeMemory(dev, m, NULL);
}

// ---------- 5. compute ----------
static void t_compute(void) {
    VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo dci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 1, &b};
    VkDescriptorSetLayout dsl; CHECK(vkCreateDescriptorSetLayout(dev, &dci, NULL, &dsl));
    VkPipelineLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &dsl, 0, NULL};
    VkPipelineLayout pl; CHECK(vkCreatePipelineLayout(dev, &lci, NULL, &pl));
    VkShaderModule cs = shader(twice_comp, sizeof twice_comp);
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, cs, "main", NULL}, pl, VK_NULL_HANDLE, -1};
    VkPipeline pipe; CHECK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ci, NULL, &pipe));
    vkDestroyShaderModule(dev, cs, NULL);
    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
    VkDescriptorPoolCreateInfo pci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, 1, &ps};
    VkDescriptorPool dp; CHECK(vkCreateDescriptorPool(dev, &pci, NULL, &dp));
    VkDescriptorSetAllocateInfo dai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, dp, 1, &dsl};
    VkDescriptorSet set; CHECK(vkAllocateDescriptorSets(dev, &dai, &set));
    VkDeviceMemory m = alloc_mem(4096, 2);   // the cached type
    uint32_t *p; CHECK(vkMapMemory(dev, m, 0, VK_WHOLE_SIZE, 0, (void **)&p));
    for (int i = 0; i < 64; i++) { p[i] = (uint32_t)(i * 3); p[64 + i] = 0; }
    VkBuffer sb = make_buffer(512, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, m, 0);
    VkDescriptorBufferInfo dbi = {sb, 0, 512};
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &dbi, NULL};
    vkUpdateDescriptorSets(dev, 1, &w, 0, NULL);
    VkCommandBuffer cb = cmd_begin();
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &set, 0, NULL);
    vkCmdDispatch(cb, 1, 1, 1);
    barrier(cb);
    VkFence f = cmd_submit(cb, 0);
    CHECK(vkQueueWaitIdle(queue));   // an idle wait shows the results too
    int bad = 0; for (int i = 0; i < 64; i++) bad += p[64 + i] != (uint32_t)(i * 6 + 1);
    EXPECT("compute: storage buffer doubled plus one (words wrong)", 0, bad);
    vkDestroyFence(dev, f, NULL); vkFreeCommandBuffers(dev, g_pool, 1, &cb);
    vkDestroyBuffer(dev, sb, NULL); vkUnmapMemory(dev, m); vkFreeMemory(dev, m, NULL);
    vkDestroyPipeline(dev, pipe, NULL); vkDestroyDescriptorPool(dev, dp, NULL); vkDestroyPipelineLayout(dev, pl, NULL); vkDestroyDescriptorSetLayout(dev, dsl, NULL);
}

// ---------- 6. events, queries, the pipeline cache, entry points not done, the lookup ----------
static void t_misc(void) {
    VkEventCreateInfo ei = {VK_STRUCTURE_TYPE_EVENT_CREATE_INFO};
    VkEvent e; CHECK(vkCreateEvent(dev, &ei, NULL, &e));
    EXPECT("event: reset at first", VK_EVENT_RESET, vkGetEventStatus(dev, e));
    CHECK(vkSetEvent(dev, e));
    EXPECT("event: set by the host", VK_EVENT_SET, vkGetEventStatus(dev, e));
    vkDestroyEvent(dev, e, NULL);
    VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_TIMESTAMP, 2, 0};
    VkQueryPool qp; CHECK(vkCreateQueryPool(dev, &qi, NULL, &qp));
    VkCommandBuffer cb = cmd_begin();
    vkCmdResetQueryPool(cb, qp, 0, 2);
    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qp, 0);
    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, 1);
    cmd_submit(cb, 1);
    uint64_t ts[2] = {0};
    EXPECT("timestamps: results ready", VK_SUCCESS, vkGetQueryPoolResults(dev, qp, 0, 2, sizeof ts, ts, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
    EXPECT("timestamps: in order", 1, ts[1] >= ts[0]);
    vkDestroyQueryPool(dev, qp, NULL);
    // a cache saved on another device (the console's driver): dropped, the cache made empty
    uint8_t foreign[64] = {0}; uint32_t hdr[4] = {32, VK_PIPELINE_CACHE_HEADER_VERSION_ONE, 0x10de, 0x92ba}; memcpy(foreign, hdr, sizeof hdr);
    VkPipelineCacheCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, NULL, 0, sizeof foreign, foreign};
    VkPipelineCache pc; EXPECT("pipeline cache from another device: made", VK_SUCCESS, vkCreatePipelineCache(dev, &ci, NULL, &pc));
    size_t n = 0; CHECK(vkGetPipelineCacheData(dev, pc, &n, NULL));
    uint8_t *data = malloc(n ? n : 1); CHECK(vkGetPipelineCacheData(dev, pc, &n, data));
    uint32_t got[2] = {0}; if (n >= 16) memcpy(got, data + 8, 8);
    EXPECT("pipeline cache data: this driver's header, not the foreign one", 1, n >= 32 && got[0] != 0x10de);
    VkPipelineCache pc2; ci.initialDataSize = n; ci.pInitialData = data;
    EXPECT("pipeline cache from this device: made", VK_SUCCESS, vkCreatePipelineCache(dev, &ci, NULL, &pc2));
    vkDestroyPipelineCache(dev, pc, NULL); vkDestroyPipelineCache(dev, pc2, NULL); free(data);
    EXPECT("vkQueueBindSparse (TODO): an error, no crash", VK_ERROR_FEATURE_NOT_PRESENT, vkQueueBindSparse(queue, 0, NULL, VK_NULL_HANDLE));
    EXPECT("lookup: an unknown name is null", 1, gipa(inst, "vkNotAFunction") == NULL);
    EXPECT("lookup: a KHR name finds the core function", 1, gipa(inst, "vkGetPhysicalDeviceProperties2KHR") == gipa(inst, "vkGetPhysicalDeviceProperties2"));
    EXPECT("lookup: an EXT dynamic state command", 1, vkGetDeviceProcAddr(dev, "vkCmdSetCullModeEXT") != NULL);
}

// ---------- 7. the console's window ----------
static VkSurfaceKHR g_surf; static VkSwapchainKHR g_sc; static VkImage g_scimg[4]; static uint32_t g_nsc;
static VkSemaphore g_acq, g_rdy;
// Acquire, clear to a colour, present
static void present_color(float r, float g, float b) {
    uint32_t k = 0;
    CHECK(vkAcquireNextImageKHR(dev, g_sc, UINT64_MAX, g_acq, VK_NULL_HANDLE, &k));
    VkCommandBuffer cb = cmd_begin();
    img_barrier(cb, g_scimg[k], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkClearColorValue c = {{r, g, b, 1}}; VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cb, g_scimg[k], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c, 1, &all);
    img_barrier(cb, g_scimg[k], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    CHECK(vkEndCommandBuffer(cb));
    VkPipelineStageFlags st = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; VkFence f; CHECK(vkCreateFence(dev, &fi, NULL, &f));
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 1, &g_acq, &st, 1, &cb, 1, &g_rdy};
    CHECK(vkQueueSubmit(queue, 1, &si, f));
    VkResult res = VK_ERROR_UNKNOWN;
    VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, NULL, 1, &g_rdy, 1, &g_sc, &k, &res};
    CHECK(vkQueuePresentKHR(queue, &pi));
    EXPECT("present: result", VK_SUCCESS, res);
    CHECK(vkWaitForFences(dev, 1, &f, VK_TRUE, UINT64_MAX)); vkDestroyFence(dev, f, NULL); vkFreeCommandBuffers(dev, g_pool, 1, &cb);
}
static void t_window(void) {
    VkViSurfaceCreateInfoNN si = {VK_STRUCTURE_TYPE_VI_SURFACE_CREATE_INFO_NN, NULL, 0, (void *)0x1234};
    CHECK(vkCreateViSurfaceNN(inst, &si, NULL, &g_surf));
    VkSurfaceCapabilitiesKHR cap; CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, g_surf, &cap));
    EXPECT("VI surface: 1280 wide (handheld)", 1280, cap.currentExtent.width);
    EXPECT("VI surface: 720 high", 720, cap.currentExtent.height);
    uint32_t nf = 0; CHECK(vkGetPhysicalDeviceSurfaceFormatsKHR(pd, g_surf, &nf, NULL));
    EXPECT("VI surface: four formats", 4, nf);
    VkSwapchainCreateInfoKHR ci = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, NULL, 0, g_surf, 3, VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR, cap.currentExtent, 1,
                                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
                                   VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_PRESENT_MODE_FIFO_KHR, VK_TRUE, VK_NULL_HANDLE};
    CHECK(vkCreateSwapchainKHR(dev, &ci, NULL, &g_sc));
    g_nsc = 4; CHECK(vkGetSwapchainImagesKHR(dev, g_sc, &g_nsc, g_scimg));
    EXPECT("swapchain: three images", 3, g_nsc);
    VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    CHECK(vkCreateSemaphore(dev, &sci, NULL, &g_acq)); CHECK(vkCreateSemaphore(dev, &sci, NULL, &g_rdy));
    // no window: the offscreen screen gets the image
    present_color(1, 1, 0);   // yellow
    uint8_t *rgba = NULL; uint32_t w = 0, h = 0; uint64_t count = 0;
    EXPECT("offscreen present: a picture", 1, vkp_screen(&rgba, &w, &h, &count));
    EXPECT("offscreen present: 1280 wide", 1280, w);
    EXPECT("offscreen present: 720 high", 720, h);
    EXPECT_RGBA("offscreen present: yellow (BGRA read as RGBA)", 0xffff00ff, rgba ? px(rgba + ((size_t)360 * w + 640) * 4) : 0);
    free(rgba); rgba = NULL;
    // a window: the replay's swapchain on a headless surface, read back
    if (vkr_test_surface_headless(320, 180)) {
        vkr_test_present_readback(1);
        present_color(0, 1, 1);   // cyan
        present_color(1, 0, 1);   // magenta
        uint64_t before = count;
        EXPECT("window present: a picture", 1, vkp_screen(&rgba, &w, &h, &count));
        EXPECT("window present: two more pictures", before + 2, count);
        EXPECT("window present: the window's width", 320, w);
        EXPECT("window present: the window's height", 180, h);
        EXPECT_RGBA("window present: magenta", 0xff00ffff, rgba ? px(rgba + ((size_t)90 * w + 160) * 4) : 0);
        free(rgba);
        uint32_t sw, sh; uint64_t presents, made, dropped;
        vkr_test_swapchain(&sw, &sh, &presents, &made, &dropped);
        EXPECT("window present: the replay's swapchain presented twice", 2, presents);
        EXPECT("window present: none dropped", 0, dropped);
        vkr_test_present_readback(0);
        CHECK(vkDeviceWaitIdle(dev));
        vkr_front_surface_lost();
    } else printf("  (no VK_EXT_headless_surface here: the window present is not checked)\n");
    // every image held: an acquire with no time to wait
    uint32_t k[3];
    for (int i = 0; i < 3; i++) {
        VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; VkFence f; CHECK(vkCreateFence(dev, &fi, NULL, &f));
        CHECK(vkAcquireNextImageKHR(dev, g_sc, UINT64_MAX, VK_NULL_HANDLE, f, &k[i]));
        CHECK(vkWaitForFences(dev, 1, &f, VK_TRUE, UINT64_MAX)); vkDestroyFence(dev, f, NULL);
    }
    uint32_t k4 = 99;
    EXPECT("acquire with every image held: not ready", VK_NOT_READY, vkAcquireNextImageKHR(dev, g_sc, 0, VK_NULL_HANDLE, VK_NULL_HANDLE, &k4));
    CHECK(vkDeviceWaitIdle(dev));
    vkDestroySemaphore(dev, g_acq, NULL); vkDestroySemaphore(dev, g_rdy, NULL);
    vkDestroySwapchainKHR(dev, g_sc, NULL);
    vkDestroySurfaceKHR(inst, g_surf, NULL);
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *mode = getenv("DM_VK_POOL"); if (!mode || !*mode) mode = "auto";
    printf("t_vk_pass: guest Vulkan's pass-through layer (DM_VK_POOL=%s)\n", mode);
    gipa = (PFN_vkGetInstanceProcAddr)import("vkGetInstanceProcAddr");
    if (!gipa) { printf("FAIL no vkGetInstanceProcAddr in the import table\n"); return 1; }
#define L(name) name = (PFN_##name)gipa(NULL, #name); if (!name) { printf("FAIL no %s\n", #name); return 1; }
    FNS(L)
    t_device();
    t_memory(mode);
    t_render();
    t_image_in_guest_memory();
    t_compute();
    t_misc();
    t_window();
    vkDestroyPipeline(dev, g_pipe, NULL); vkDestroyPipelineLayout(dev, g_pl, NULL); vkDestroyDescriptorSetLayout(dev, g_dsl, NULL);
    vkDestroyDescriptorPool(dev, g_dp, NULL); vkDestroyRenderPass(dev, g_rp, NULL);
    vkDestroyCommandPool(dev, g_pool, NULL);
    vkDestroyDevice(dev, NULL); vkDestroyInstance(inst, NULL);
    printf("%d of %d checks passed (DM_VK_POOL=%s)\n", g_n - g_fail, g_n, mode);
    return g_fail != 0;
}
