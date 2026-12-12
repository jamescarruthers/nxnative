// The Vulkan device of the replay: the loader, a headless instance and device (no surface yet: the Android window comes later, vkr_submit.c presents into an offscreen image),
// the table of device features the layer asks for, memory types, plain buffers and the barriers every other file uses.
#include "vkr.h"
#include <dlfcn.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

void dm_log(const char *fmt, ...);
void vkr_log(const char *fmt, ...) {
    char line[1024]; va_list ap; va_start(ap, fmt); vsnprintf(line, sizeof line, fmt, ap); va_end(ap);
    dm_log("[dm] %s", line);
}

#define VKR_DEF(f) PFN_##f f;
VKR_GLOBAL_FNS(VKR_DEF) VKR_INSTANCE_FNS(VKR_DEF) VKR_DEVICE_FNS(VKR_DEF) VKR_OPTIONAL_DEVICE_FNS(VKR_DEF) VKR_OPTIONAL_INSTANCE_FNS(VKR_DEF)
#undef VKR_DEF
vkr_dev g_vk;

// What the layer asks of the device, as the keys dm/android/probes/vk_features.c prints them, so that a phone's probe output can be held against it (vkr_coverage.py --probe).
// REQUIRED: no device without it. WANTED: enabled when offered; without it a feature of NVN is missing or emulated (the use says which). OPTIONAL: used when offered.
// One entry per line, in this form: vkr_coverage.py reads the table from this file
const vkr_feature vkr_features[] = {
    {"api_version", VKR_REQUIRED, "Vulkan 1.3: the core features below"},
    {"vk13.dynamicRendering", VKR_REQUIRED, "render passes begin and end where the record stream changes render targets; no VkRenderPass or framebuffer objects"},
    {"vk13.synchronization2", VKR_REQUIRED, "vkCmdPipelineBarrier2 and vkQueueSubmit2"},
    {"vk12.timelineSemaphore", VKR_REQUIRED, "one timeline semaphore counts submissions: the fence values of mtl_sub_commit / mtl_wait"},
    {"vk13.maintenance4", VKR_OPTIONAL, "not used yet"},
    {"feature.independentBlend", VKR_WANTED, "NVN blend state per color target (without it every target takes target 0's blend)"},
    {"feature.dualSrcBlend", VKR_WANTED, "NVN blend factors SRC1_* (NVN_BLEND_FUNC_SRC1_COLOR...)"},
    {"feature.logicOp", VKR_WANTED, "NVN color state logic ops (ColorStateSetLogicOp)"},
    {"feature.depthClamp", VKR_WANTED, "SetDepthClamp"},
    {"feature.fillModeNonSolid", VKR_WANTED, "polygon modes POINT and LINE"},
    {"feature.depthBounds", VKR_WANTED, "SetDepthBounds (the Adreno 740 has it; lavapipe does not)"},
    {"feature.depthBiasClamp", VKR_WANTED, "the clamp of SetPolygonOffsetClamp"},
    {"feature.samplerAnisotropy", VKR_WANTED, "sampler anisotropy"},
    {"feature.wideLines", VKR_OPTIONAL, "SetLineWidth above 1"},
    {"vk12.samplerMirrorClampToEdge", VKR_WANTED, "wrap modes MIRROR_CLAMP and MIRROR_CLAMP_TO_EDGE (without it MIRRORED_REPEAT)"},
    {"feature.textureCompressionASTC_LDR", VKR_WANTED, "ASTC textures as they are stored (Switch 2 games use them; the Adreno 740 has them)"},
    {"feature.textureCompressionBC", VKR_OPTIONAL, "BC1-7 textures as they are stored; without it BC1-5 and BC7 are decoded on the CPU at upload (vkr_bc.c; DM_VK_BC=cpu forces it), BC6H is not drawn"},
    {"feature.tessellationShader", VKR_WANTED, "tessellation, native: patch draws with the program's hull and domain shaders (without it they are not drawn)"},
    {"ext.VK_EXT_transform_feedback", VKR_WANTED, "transform feedback, native (BeginTransformFeedback..., DrawTransformFeedback, TF_PRIMITIVES_WRITTEN counters); without it captures are not made"},
    {"feature.multiViewport", VKR_WANTED, "viewports and scissors past the first (SetViewports / SetScissors with first + count > 1)"},
    {"ext.VK_EXT_external_memory_host", VKR_WANTED, "memory pools on the guest's own pages, zero-copy (DM_VK_POOL=import); without it the copy backing"},
    {"limit.minImportedHostPointerAlignment", VKR_WANTED, "pools whose range is not aligned to it fall back to the copy backing"},
    {"dcc.depthClipControl", VKR_WANTED, "NVN's default depth mode (near = -w) as the device's own clip space; without it the shaders' DMSH_VK_SPEC_DEPTH_GL rewrite"},
    {"ext.VK_KHR_index_type_uint8", VKR_WANTED, "NVN_INDEX_TYPE_UNSIGNED_BYTE index buffers (or VK_EXT_index_type_uint8)"},
    {"cbc.customBorderColors", VKR_WANTED, "sampler border colors other than the three Vulkan has (with customBorderColorWithoutFormat; without them the nearest of the three)"},
    {"vk12.samplerFilterMinmax", VKR_WANTED, "sampler reduction modes MIN and MAX (without it the average)"},
    {"vk12.drawIndirectCount", VKR_WANTED, "indirect-count multi-draws (MultiDrawArrays / MultiDrawElementsIndirectCount) as vkCmdDraw*IndirectCount; without it they are not drawn"},
    {"feature.multiDrawIndirect", VKR_OPTIONAL, "enabled when offered (indirect draws of more than one record)"},
    {"feature.drawIndirectFirstInstance", VKR_WANTED, "a base instance in an indirect draw's record"},
    {"vk12.hostQueryReset", VKR_WANTED, "a submission's occlusion query pool is reset on the host once it completed (Vulkan 1.2 requires it); without it SAMPLES_PASSED reports 0"},
    {"feature.geometryShader", VKR_WANTED, "geometry shaders, native (without it a program with one is not drawn)"},
    {"feature.fragmentStoresAndAtomics", VKR_WANTED, "pixel shaders that write storage buffers or images"},
    {"feature.vertexPipelineStoresAndAtomics", VKR_WANTED, "vertex, tessellation and geometry shaders that write storage buffers or images"},
    {"feature.shaderStorageImageReadWithoutFormat", VKR_WANTED, "storage images the translator declares with no format, read"},
    {"feature.shaderStorageImageWriteWithoutFormat", VKR_WANTED, "storage images the translator declares with no format, written"},
    {"feature.shaderStorageImageExtendedFormats", VKR_WANTED, "storage images of the extended formats (RG16F, R11G11B10F...)"},
    {"feature.pipelineStatisticsQuery", VKR_WANTED, "the pipeline statistics counters (INPUT_VERTICES ... CLIPPER_OUTPUT_PRIMITIVES); without it they report 0"},
    {"feature.occlusionQueryPrecise", VKR_WANTED, "SAMPLES_PASSED counters as sample counts; without it a report may read 1 for any number of samples"},
};
const unsigned vkr_nfeatures = sizeof vkr_features / sizeof *vkr_features;

static void *g_lib;
static int load_lib(void) {
    const char *names[] = {"libvulkan.so.1", "libvulkan.so"};
    for (unsigned i = 0; i < 2 && !g_lib; i++) g_lib = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
    if (!g_lib) { VKR_LOG("[RED] [vk] no Vulkan loader (libvulkan.so): %s", dlerror()); return 0; }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(g_lib, "vkGetInstanceProcAddr");
    if (!gipa) { VKR_LOG("[RED] [vk] the Vulkan loader has no vkGetInstanceProcAddr"); return 0; }
#define G(f) f = (PFN_##f)gipa(NULL, #f);
    VKR_GLOBAL_FNS(G)
#undef G
    return vkCreateInstance != NULL;
}

static int has_ext(const VkExtensionProperties *e, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; i++) if (!strcmp(e[i].extensionName, name)) return 1;
    return 0;
}

uint32_t vkr_mem_type(uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < g_vk.mem.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (g_vk.mem.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

static int init_device(void) {
    if (!load_lib()) return 0;
    uint32_t api = VK_API_VERSION_1_0;
    if (vkEnumerateInstanceVersion) vkEnumerateInstanceVersion(&api);
    if (api < VK_API_VERSION_1_3) { VKR_LOG("[RED] [vk] the Vulkan loader offers %u.%u: the replay needs 1.3", VK_API_VERSION_MAJOR(api), VK_API_VERSION_MINOR(api)); return 0; }
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "nxnative", 1, "dm-vkr", 1, VK_API_VERSION_1_3};
    // the surface extensions, when the loader has them: the platform's window (VK_KHR_android_surface on Android) and the headless surface the Linux tests present to
    uint32_t nie = 0; vkEnumerateInstanceExtensionProperties(NULL, &nie, NULL);
    VkExtensionProperties *iext = calloc(nie ? nie : 1, sizeof *iext); vkEnumerateInstanceExtensionProperties(NULL, &nie, iext);
    const char *ien[4]; uint32_t nien = 0;
    g_vk.surface = has_ext(iext, nie, VK_KHR_SURFACE_EXTENSION_NAME);
#ifdef __ANDROID__
    g_vk.android = g_vk.surface && has_ext(iext, nie, "VK_KHR_android_surface");
#endif
    g_vk.headless = g_vk.surface && has_ext(iext, nie, VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME);
    free(iext);
    if (g_vk.surface) ien[nien++] = VK_KHR_SURFACE_EXTENSION_NAME;
    if (g_vk.android) ien[nien++] = "VK_KHR_android_surface";
    if (g_vk.headless) ien[nien++] = VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME;
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, nien, ien};
    VkResult r = vkCreateInstance(&ici, NULL, &g_vk.inst);
    if (r) { VKR_LOG("[RED] [vk] vkCreateInstance: %d", r); return 0; }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(g_lib, "vkGetInstanceProcAddr");
#define I(f) f = (PFN_##f)gipa(g_vk.inst, #f); if (!f) { VKR_LOG("[RED] [vk] no %s", #f); return 0; }
    VKR_INSTANCE_FNS(I)
#undef I
    g_vk.gipa = (void *(*)(VkInstance, const char *))gipa;
#define OI(f) f = (PFN_##f)gipa(g_vk.inst, #f);
    VKR_OPTIONAL_INSTANCE_FNS(OI)
#undef OI
    if (!vkDestroySurfaceKHR || !vkGetPhysicalDeviceSurfaceCapabilitiesKHR || !vkGetPhysicalDeviceSurfaceFormatsKHR) g_vk.surface = g_vk.android = g_vk.headless = 0;
    if (!vkCreateHeadlessSurfaceEXT) g_vk.headless = 0;
    uint32_t nd = 0; vkEnumeratePhysicalDevices(g_vk.inst, &nd, NULL);
    if (!nd) { VKR_LOG("[RED] [vk] no Vulkan device"); return 0; }
    VkPhysicalDevice pd[16]; if (nd > 16) nd = 16; vkEnumeratePhysicalDevices(g_vk.inst, &nd, pd);
    const char *want = getenv("DM_VK_DEVICE");   // a device index, when the machine has several (a Linux desktop with lavapipe beside a GPU)
    g_vk.phys = pd[want ? (unsigned)atoi(want) % nd : 0];
    vkGetPhysicalDeviceProperties(g_vk.phys, &g_vk.props);
    if (g_vk.props.apiVersion < VK_API_VERSION_1_3) { VKR_LOG("[RED] [vk] %s offers Vulkan %u.%u: the replay needs 1.3", g_vk.props.deviceName, VK_API_VERSION_MAJOR(g_vk.props.apiVersion), VK_API_VERSION_MINOR(g_vk.props.apiVersion)); return 0; }
    vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &g_vk.mem);
    uint32_t nq = 0; vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nq, NULL);
    VkQueueFamilyProperties qp[16]; if (nq > 16) nq = 16; vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nq, qp);
    g_vk.qfam = UINT32_MAX;
    for (uint32_t i = 0; i < nq && g_vk.qfam == UINT32_MAX; i++) if ((qp[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) == (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) g_vk.qfam = i;
    if (g_vk.qfam == UINT32_MAX) { VKR_LOG("[RED] [vk] no graphics and compute queue"); return 0; }

    uint32_t ne = 0; vkEnumerateDeviceExtensionProperties(g_vk.phys, NULL, &ne, NULL);
    VkExtensionProperties *ext = calloc(ne ? ne : 1, sizeof *ext); vkEnumerateDeviceExtensionProperties(g_vk.phys, NULL, &ne, ext);
    VkPhysicalDeviceDepthClipControlFeaturesEXT dcc = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT};
    VkPhysicalDeviceIndexTypeUint8FeaturesKHR u8 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INDEX_TYPE_UINT8_FEATURES_KHR};
    VkPhysicalDeviceCustomBorderColorFeaturesEXT cbc = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    VkPhysicalDeviceTransformFeedbackFeaturesEXT xfb = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT};
    VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f13};
    VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f12};
    const char *en[16]; uint32_t nen = 0;
    void **tail = &f13.pNext;
    int has_dcc = has_ext(ext, ne, VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME), has_u8k = has_ext(ext, ne, VK_KHR_INDEX_TYPE_UINT8_EXTENSION_NAME),
        has_u8e = has_ext(ext, ne, VK_EXT_INDEX_TYPE_UINT8_EXTENSION_NAME), has_cbc = has_ext(ext, ne, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME),
        has_xfb = has_ext(ext, ne, VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME);
    g_vk.emh = has_ext(ext, ne, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);   // its dependency VK_KHR_external_memory is core in 1.1
    g_vk.swapchain = g_vk.surface && has_ext(ext, ne, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    if (has_dcc) { *tail = &dcc; tail = &dcc.pNext; }
    if (has_u8k || has_u8e) { *tail = &u8; tail = &u8.pNext; }
    if (has_cbc) { *tail = &cbc; tail = &cbc.pNext; }
    if (has_xfb) { *tail = &xfb; tail = &xfb.pNext; }
    vkGetPhysicalDeviceFeatures2(g_vk.phys, &f2);
    free(ext);
    if (!f13.dynamicRendering || !f13.synchronization2 || !f12.timelineSemaphore) {
        VKR_LOG("[RED] [vk] %s lacks a required feature: dynamicRendering %d, synchronization2 %d, timelineSemaphore %d", g_vk.props.deviceName, f13.dynamicRendering, f13.synchronization2, f12.timelineSemaphore);
        return 0;
    }
    // enable exactly what the table names, when offered
    VkPhysicalDeviceFeatures on = {0};
    const VkPhysicalDeviceFeatures *f = &f2.features;
    g_vk.independent_blend = on.independentBlend = f->independentBlend;
    g_vk.dual_src = on.dualSrcBlend = f->dualSrcBlend;
    g_vk.logic_op = on.logicOp = f->logicOp;
    g_vk.depth_clamp = on.depthClamp = f->depthClamp;
    g_vk.fill_non_solid = on.fillModeNonSolid = f->fillModeNonSolid;
    g_vk.depth_bounds = on.depthBounds = f->depthBounds;
    g_vk.aniso = on.samplerAnisotropy = f->samplerAnisotropy;
    g_vk.wide_lines = on.wideLines = f->wideLines;
    g_vk.depth_bias_clamp = on.depthBiasClamp = f->depthBiasClamp;
    g_vk.astc = on.textureCompressionASTC_LDR = f->textureCompressionASTC_LDR;
    g_vk.bc = on.textureCompressionBC = f->textureCompressionBC;
    const char *bcm = getenv("DM_VK_BC");   // "cpu": decode BC on the CPU even where the device has it (tests, and a check of the decoder on a phone)
    g_vk.bc_off = !g_vk.bc || (bcm && !strcmp(bcm, "cpu"));
    g_vk.tess = on.tessellationShader = f->tessellationShader;
    g_vk.multi_viewport = on.multiViewport = f->multiViewport;
    VkPhysicalDeviceVulkan13Features e13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES}; e13.dynamicRendering = 1; e13.synchronization2 = 1;
    VkPhysicalDeviceVulkan12Features e12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &e13}; e12.timelineSemaphore = 1;
    g_vk.mirror_clamp = e12.samplerMirrorClampToEdge = f12.samplerMirrorClampToEdge;
    g_vk.minmax = e12.samplerFilterMinmax = f12.samplerFilterMinmax;
    g_vk.draw_indirect_count = e12.drawIndirectCount = f12.drawIndirectCount;
    g_vk.host_query_reset = e12.hostQueryReset = f12.hostQueryReset;   // required by Vulkan 1.2: a submission's occlusion queries are reset on the host once it completed
    g_vk.multi_draw_indirect = on.multiDrawIndirect = f->multiDrawIndirect;
    g_vk.draw_indirect_first_instance = on.drawIndirectFirstInstance = f->drawIndirectFirstInstance;
    g_vk.occlusion_precise = on.occlusionQueryPrecise = f->occlusionQueryPrecise;
    g_vk.pipeline_stats = on.pipelineStatisticsQuery = f->pipelineStatisticsQuery;
    g_vk.geometry = on.geometryShader = f->geometryShader;
    g_vk.frag_stores = on.fragmentStoresAndAtomics = f->fragmentStoresAndAtomics;
    g_vk.vtx_stores = on.vertexPipelineStoresAndAtomics = f->vertexPipelineStoresAndAtomics;
    g_vk.img_rw_nofmt = (on.shaderStorageImageReadWithoutFormat = f->shaderStorageImageReadWithoutFormat) & (on.shaderStorageImageWriteWithoutFormat = f->shaderStorageImageWriteWithoutFormat);
    on.shaderStorageImageExtendedFormats = f->shaderStorageImageExtendedFormats;
    VkPhysicalDeviceDepthClipControlFeaturesEXT edcc = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT};
    VkPhysicalDeviceIndexTypeUint8FeaturesKHR eu8 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INDEX_TYPE_UINT8_FEATURES_KHR};
    VkPhysicalDeviceCustomBorderColorFeaturesEXT ecbc = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    VkPhysicalDeviceTransformFeedbackFeaturesEXT exfb = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT};
    tail = &e13.pNext;
    if (has_dcc && dcc.depthClipControl) { edcc.depthClipControl = 1; *tail = &edcc; tail = &edcc.pNext; en[nen++] = VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME; g_vk.dcc = 1; }
    if ((has_u8k || has_u8e) && u8.indexTypeUint8) { eu8.indexTypeUint8 = 1; *tail = &eu8; tail = &eu8.pNext; en[nen++] = has_u8k ? VK_KHR_INDEX_TYPE_UINT8_EXTENSION_NAME : VK_EXT_INDEX_TYPE_UINT8_EXTENSION_NAME; g_vk.u8 = 1; }
    if (has_cbc && cbc.customBorderColors) { ecbc.customBorderColors = 1; ecbc.customBorderColorWithoutFormat = cbc.customBorderColorWithoutFormat; *tail = &ecbc; tail = &ecbc.pNext; en[nen++] = VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME; g_vk.cbc = 1; g_vk.cbc_nofmt = cbc.customBorderColorWithoutFormat; }
    if (has_xfb && xfb.transformFeedback) { exfb.transformFeedback = 1; *tail = &exfb; tail = &exfb.pNext; en[nen++] = VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME; g_vk.xfb = 1; }
    if (g_vk.emh) en[nen++] = VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME;   // VK_KHR_external_memory is core in 1.1
    if (g_vk.swapchain) en[nen++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, g_vk.qfam, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &e12, 0, 1, &qci, 0, NULL, nen, en, &on};
    r = vkCreateDevice(g_vk.phys, &dci, NULL, &g_vk.dev);
    if (r) { VKR_LOG("[RED] [vk] vkCreateDevice: %d", r); return 0; }
#define D(f) f = (PFN_##f)vkGetDeviceProcAddr(g_vk.dev, #f); if (!f) { VKR_LOG("[RED] [vk] no %s", #f); return 0; }
    VKR_DEVICE_FNS(D)
#undef D
#define O(f) f = (PFN_##f)vkGetDeviceProcAddr(g_vk.dev, #f);
    VKR_OPTIONAL_DEVICE_FNS(O)
#undef O
    if (g_vk.swapchain && (!vkCreateSwapchainKHR || !vkAcquireNextImageKHR || !vkQueuePresentKHR)) g_vk.swapchain = 0;
    if (g_vk.emh) {
        VkPhysicalDeviceExternalMemoryHostPropertiesEXT h = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &h};
        vkGetPhysicalDeviceProperties2(g_vk.phys, &p2);
        g_vk.import_align = h.minImportedHostPointerAlignment;
        if (!vkGetMemoryHostPointerPropertiesEXT) g_vk.emh = 0;
    }
    if (g_vk.cbc) {
        VkPhysicalDeviceCustomBorderColorPropertiesEXT cp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &cp};
        vkGetPhysicalDeviceProperties2(g_vk.phys, &p2);
        g_vk.cbc_max = cp.maxCustomBorderColorSamplers;
    }
    if (g_vk.xfb) {
        VkPhysicalDeviceTransformFeedbackPropertiesEXT xp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &xp};
        vkGetPhysicalDeviceProperties2(g_vk.phys, &p2);
        g_vk.xfb_query = xp.transformFeedbackQueries; g_vk.xfb_draw = xp.transformFeedbackDraw;
        if (!vkCmdBindTransformFeedbackBuffersEXT || !vkCmdBeginTransformFeedbackEXT || !vkCmdEndTransformFeedbackEXT) g_vk.xfb = 0;
        if (!vkCmdDrawIndirectByteCountEXT) g_vk.xfb_draw = 0;
        if (!vkCmdBeginQueryIndexedEXT || !vkCmdEndQueryIndexedEXT) g_vk.xfb_query = 0;
    }
    if (g_vk.pipeline_stats)   // the statistics a query counts: every one NVN has, but the tessellation and geometry ones only with their stages
        for (int i = 0; i < VKR_NSTATS; i++) {
            uint32_t b = vkr_stat_bit[i];
            if ((b & (VK_QUERY_PIPELINE_STATISTIC_TESSELLATION_CONTROL_SHADER_PATCHES_BIT | VK_QUERY_PIPELINE_STATISTIC_TESSELLATION_EVALUATION_SHADER_INVOCATIONS_BIT)) && !g_vk.tess) continue;
            if ((b & (VK_QUERY_PIPELINE_STATISTIC_GEOMETRY_SHADER_INVOCATIONS_BIT | VK_QUERY_PIPELINE_STATISTIC_GEOMETRY_SHADER_PRIMITIVES_BIT)) && !g_vk.geometry) continue;
            g_vk.stat_bits |= b;
        }
    vkGetDeviceQueue(g_vk.dev, g_vk.qfam, 0, &g_vk.queue);
    VKR_LOG("[vk] device %s (Vulkan %u.%u.%u, driver %#x): host-pointer import %s (alignment %llu), depth clip control %d, uint8 indices %d, custom border colors %d, ASTC %d, BC %d%s, tessellation %d, transform feedback %d (queries %d, draws %d)",
            g_vk.props.deviceName, VK_API_VERSION_MAJOR(g_vk.props.apiVersion), VK_API_VERSION_MINOR(g_vk.props.apiVersion), VK_API_VERSION_PATCH(g_vk.props.apiVersion),
            g_vk.props.driverVersion, g_vk.emh ? "yes" : "no", (unsigned long long)g_vk.import_align, g_vk.dcc, g_vk.u8, g_vk.cbc, g_vk.astc, g_vk.bc, g_vk.bc_off ? " (decoded on the CPU)" : "", g_vk.tess, g_vk.xfb, g_vk.xfb_query, g_vk.xfb_draw);
    return 1;
}

void vkr_submit_init(void);
static pthread_once_t g_once = PTHREAD_ONCE_INIT; static int g_up;
static void init_once(void) {
    g_up = init_device();
    if (g_up) { vkr_fmt_init(); vkr_submit_init(); }
    else VKR_LOG("[RED] [vk] no Vulkan device: the replay draws nothing, and every fence completes at once");
}
int vkr_init(void) { pthread_once(&g_once, init_once); return g_up; }
void mtl_init(void) { vkr_init(); }

int vkr_buffer_make(vkr_buffer *b, VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags props) {
    memset(b, 0, sizeof *b);
    VkBufferCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size ? size : 16, usage, VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    if (vkCreateBuffer(g_vk.dev, &ci, NULL, &b->buf)) return 0;
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(g_vk.dev, b->buf, &mr);
    uint32_t t = vkr_mem_type(mr.memoryTypeBits, props);
    if (t == UINT32_MAX && (props & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) t = vkr_mem_type(mr.memoryTypeBits, props & ~(VkMemoryPropertyFlags)VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, t};
    if (t == UINT32_MAX || vkAllocateMemory(g_vk.dev, &ai, NULL, &b->mem)) { vkDestroyBuffer(g_vk.dev, b->buf, NULL); b->buf = VK_NULL_HANDLE; return 0; }
    vkBindBufferMemory(g_vk.dev, b->buf, b->mem, 0);
    if (props & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) vkMapMemory(g_vk.dev, b->mem, 0, VK_WHOLE_SIZE, 0, &b->map);
    b->size = size;
    return 1;
}
void vkr_buffer_drop(vkr_buffer *b) {
    if (b->map) vkUnmapMemory(g_vk.dev, b->mem);
    if (b->buf) vkDestroyBuffer(g_vk.dev, b->buf, NULL);
    if (b->mem) vkFreeMemory(g_vk.dev, b->mem, NULL);
    memset(b, 0, sizeof *b);
}

void vkr_barrier_all(VkCommandBuffer cb) {
    VkMemoryBarrier2 m = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, NULL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                          VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo d = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, NULL, 0, 1, &m, 0, NULL, 0, NULL};
    vkCmdPipelineBarrier2(cb, &d);
}
void vkr_barrier_from(VkCommandBuffer cb, VkPipelineStageFlags2 src, VkAccessFlags2 src_access) {
    VkMemoryBarrier2 m = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, NULL, src, src_access, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo d = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, NULL, 0, 1, &m, 0, NULL, 0, NULL};
    vkCmdPipelineBarrier2(cb, &d);
}
void vkr_image_barrier(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier2 b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, NULL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                               VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT, from, to,
                               VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img, {aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}};
    VkDependencyInfo d = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, NULL, 0, 0, NULL, 0, NULL, 1, &b};
    vkCmdPipelineBarrier2(cb, &d);
}
