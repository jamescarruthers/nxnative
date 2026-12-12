// The instance, the physical device and the device the guest is told about, the queues, and the lookup by name. The guest's instance and device are wrappers over the shared
// instance and device of the Vulkan replay (vkr_init: one VkDevice for both layers); what the guest is told is the console's (a Tegra X1's identity, its three memory types,
// one queue family) filtered by what the shared device has enabled: a feature or extension is reported only when the device has it on, so whatever the guest enables works.
#include "vkp.h"
#include <stddef.h>

int g_vkp_log;
vkp_fns VP;
vkp_phys g_vkp_phys;

// ---------- the shared device ----------
static int g_up;
static VkPhysicalDeviceFeatures g_host_feat;           // what the physical device offers
static VkPhysicalDeviceFeatures g_feat;                // what the guest is told: the console's, enabled on the shared device
static int g_4444;                                     // VK_FORMAT_A4R4G4B4 / A4B4G4R4 sample on this device (core in Vulkan 1.3: VK_EXT_4444_formats is reported then)

// The console's core features and whether the shared device enables them. console: a Tegra X1 under NVIDIA's console driver reports it (assumed from NVIDIA's Maxwell
// drivers: every core feature but the sparse ones; no console's report has been read). shared: dm/gfx/vkr/vkr_device.c enables it when the device offers it (its `on.` lines;
// vkp_coverage.py --check fails when this table says 1 for one it no longer enables, and lists those it enables that this table does not report yet).
// A feature is reported when console and shared are 1 and the device offers it. One entry per line: vkp_coverage.py reads this table
typedef struct { const char *name; size_t off; uint8_t console, shared; } vkp_feat;
#define VKP_FEAT(n, console, shared) {#n, offsetof(VkPhysicalDeviceFeatures, n), console, shared}
static const vkp_feat k_feats[] = {
    VKP_FEAT(robustBufferAccess, 1, 0),
    VKP_FEAT(fullDrawIndexUint32, 1, 0),
    VKP_FEAT(imageCubeArray, 1, 0),
    VKP_FEAT(independentBlend, 1, 1),
    VKP_FEAT(geometryShader, 1, 1),
    VKP_FEAT(tessellationShader, 1, 1),
    VKP_FEAT(sampleRateShading, 1, 0),
    VKP_FEAT(dualSrcBlend, 1, 1),
    VKP_FEAT(logicOp, 1, 1),
    VKP_FEAT(multiDrawIndirect, 1, 1),
    VKP_FEAT(drawIndirectFirstInstance, 1, 1),
    VKP_FEAT(depthClamp, 1, 1),
    VKP_FEAT(depthBiasClamp, 1, 1),
    VKP_FEAT(fillModeNonSolid, 1, 1),
    VKP_FEAT(depthBounds, 1, 1),
    VKP_FEAT(wideLines, 1, 1),
    VKP_FEAT(largePoints, 1, 0),
    VKP_FEAT(alphaToOne, 1, 0),
    VKP_FEAT(multiViewport, 1, 1),
    VKP_FEAT(samplerAnisotropy, 1, 1),
    VKP_FEAT(textureCompressionETC2, 1, 0),
    VKP_FEAT(textureCompressionASTC_LDR, 1, 1),
    VKP_FEAT(textureCompressionBC, 1, 1),
    VKP_FEAT(occlusionQueryPrecise, 1, 1),
    VKP_FEAT(pipelineStatisticsQuery, 1, 0),
    VKP_FEAT(vertexPipelineStoresAndAtomics, 1, 1),
    VKP_FEAT(fragmentStoresAndAtomics, 1, 1),
    VKP_FEAT(shaderTessellationAndGeometryPointSize, 1, 0),
    VKP_FEAT(shaderImageGatherExtended, 1, 0),
    VKP_FEAT(shaderStorageImageExtendedFormats, 1, 1),
    VKP_FEAT(shaderStorageImageMultisample, 1, 0),
    VKP_FEAT(shaderStorageImageReadWithoutFormat, 1, 1),
    VKP_FEAT(shaderStorageImageWriteWithoutFormat, 1, 1),
    VKP_FEAT(shaderUniformBufferArrayDynamicIndexing, 1, 0),
    VKP_FEAT(shaderSampledImageArrayDynamicIndexing, 1, 0),
    VKP_FEAT(shaderStorageBufferArrayDynamicIndexing, 1, 0),
    VKP_FEAT(shaderStorageImageArrayDynamicIndexing, 1, 0),
    VKP_FEAT(shaderClipDistance, 1, 0),
    VKP_FEAT(shaderCullDistance, 1, 0),
    VKP_FEAT(shaderFloat64, 1, 0),
    VKP_FEAT(shaderInt64, 1, 0),
    VKP_FEAT(shaderInt16, 1, 0),
    VKP_FEAT(shaderResourceResidency, 0, 0),
    VKP_FEAT(shaderResourceMinLod, 1, 0),
    VKP_FEAT(sparseBinding, 0, 0),
    VKP_FEAT(sparseResidencyBuffer, 0, 0),
    VKP_FEAT(sparseResidencyImage2D, 0, 0),
    VKP_FEAT(sparseResidencyImage3D, 0, 0),
    VKP_FEAT(sparseResidency2Samples, 0, 0),
    VKP_FEAT(sparseResidency4Samples, 0, 0),
    VKP_FEAT(sparseResidency8Samples, 0, 0),
    VKP_FEAT(sparseResidency16Samples, 0, 0),
    VKP_FEAT(sparseResidencyAliased, 0, 0),
    VKP_FEAT(variableMultisampleRate, 1, 0),
    VKP_FEAT(inheritedQueries, 1, 0),
};
#define FEAT_AT(f, e) ((VkBool32 *)(void *)((uint8_t *)(f) + (e)->off))

static void up_once(void) {
    if (!vkr_init()) { VKP_LOG("[RED] [vkp] no Vulkan device: the guest's vkCreateInstance fails"); return; }
    PFN_vkGetDeviceProcAddr gdpa = vkGetDeviceProcAddr;   // vkr.h: the replay loaded it from its instance
#define D(f) VP.f = (PFN_##f)gdpa(g_vk.dev, #f); if (!VP.f) { VKP_LOG("[RED] [vkp] the device has no %s", #f); return; }
    VKP_DEV_FNS(D)
#undef D
#define I(f) VP.f = (PFN_##f)g_vk.gipa(g_vk.inst, #f); if (!VP.f) { VKP_LOG("[RED] [vkp] the instance has no %s", #f); return; }
    VKP_INST_FNS(I)
#undef I
    VP.vkGetPhysicalDeviceFeatures(g_vk.phys, &g_host_feat);
    for (size_t i = 0; i < sizeof k_feats / sizeof *k_feats; i++) {
        const vkp_feat *e = &k_feats[i];
        *FEAT_AT(&g_feat, e) = e->console && e->shared && *FEAT_AT(&g_host_feat, e);
    }
    VkFormatProperties fp4 = {0}, fp4b = {0};
    VP.vkGetPhysicalDeviceFormatProperties(g_vk.phys, VK_FORMAT_A4R4G4B4_UNORM_PACK16, &fp4);
    VP.vkGetPhysicalDeviceFormatProperties(g_vk.phys, VK_FORMAT_A4B4G4R4_UNORM_PACK16, &fp4b);
    g_4444 = (fp4.optimalTilingFeatures & fp4b.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;
    g_up = 1;
}
int vkp_up(void) { static pthread_once_t once = PTHREAD_ONCE_INIT; pthread_once(&once, up_once); return g_up; }
int vkp_host_has_bc(void) { return g_vk.bc; }

void vkp_todo(const char *name, const char *why) {
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER; static const char *seen[256]; static int n;
    pthread_mutex_lock(&mu);
    int known = 0; for (int i = 0; i < n; i++) if (seen[i] == name) known = 1;
    if (!known && n < 256) seen[n++] = name;
    pthread_mutex_unlock(&mu);
    if (!known) vkr_log("[RED] [vkp] %s is not done on the pass-through yet: %s", name, why);
}

// ---------- names ----------
static VkResult fill_names(const char *const *names, uint32_t count, uint32_t *n, VkExtensionProperties *p, const uint32_t *spec) {
    if (!p) { *n = count; return VK_SUCCESS; }
    uint32_t k = *n < count ? *n : count;
    for (uint32_t i = 0; i < k; i++) { memset(&p[i], 0, sizeof p[i]); strncpy(p[i].extensionName, names[i], VK_MAX_EXTENSION_NAME_SIZE - 1); p[i].specVersion = spec ? spec[i] : 1; }
    *n = k; return k < count ? VK_INCOMPLETE : VK_SUCCESS;
}
static int in_names(const char *const *names, uint32_t n, const char *name) { for (uint32_t i = 0; i < n; i++) if (!strcmp(names[i], name)) return 1; return 0; }
// Instance extensions: the window system and the queries the layer answers itself
static const char *const k_inst_ext[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_NN_VI_SURFACE_EXTENSION_NAME, VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME,
                                         VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME, VK_EXT_DEBUG_REPORT_EXTENSION_NAME};
#define N_INST_EXT (uint32_t)(sizeof k_inst_ext / sizeof *k_inst_ext)
// Device extensions: the swapchain (the layer's own, on the console's window), and those whose functionality is core on the shared device (Vulkan 1.3): their entry points
// with the suffix are looked up without it (vk_lookup) or hooked as the core function
static const char *const k_dev_ext[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_DESCRIPTOR_UPDATE_TEMPLATE_EXTENSION_NAME, VK_KHR_MAINTENANCE_1_EXTENSION_NAME,
                                        VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME, VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME, VK_KHR_BIND_MEMORY_2_EXTENSION_NAME,
                                        VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME, VK_EXT_4444_FORMATS_EXTENSION_NAME};
static uint32_t dev_ext_count(void) { return (uint32_t)(sizeof k_dev_ext / sizeof *k_dev_ext) - (g_4444 ? 0 : 1); }   // the 4444 formats last

// ---------- instance ----------
VKP(vkEnumerateInstanceVersion, OWN, VkResult, uint32_t *v) { *v = VK_API_VERSION_1_1; return VK_SUCCESS; }
VKP(vkEnumerateInstanceLayerProperties, OWN, VkResult, uint32_t *n, VkLayerProperties *p) { (void)p; *n = 0; return VK_SUCCESS; }
VKP(vkEnumerateInstanceExtensionProperties, OWN, VkResult, const char *layer, uint32_t *n, VkExtensionProperties *p) {
    if (layer) { *n = 0; return VK_ERROR_LAYER_NOT_PRESENT; }
    return fill_names(k_inst_ext, N_INST_EXT, n, p, NULL);
}
VKPB(vkCreateInstance, OWN, VkResult, const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *a, VkInstance *out) {
    (void)a; g_vkp_log = getenv("DM_VK_LOG") != NULL;
    const VkApplicationInfo *ai = ci->pApplicationInfo;
    VKP_LOG("CreateInstance: application %s, engine %s, API %u.%u, %u extensions, %u layers", ai && ai->pApplicationName ? ai->pApplicationName : "-",
            ai && ai->pEngineName ? ai->pEngineName : "-", ai ? VK_API_VERSION_MAJOR(ai->apiVersion) : 0, ai ? VK_API_VERSION_MINOR(ai->apiVersion) : 0,
            ci->enabledExtensionCount, ci->enabledLayerCount);
    for (uint32_t i = 0; i < ci->enabledExtensionCount; i++)
        if (!in_names(k_inst_ext, N_INST_EXT, ci->ppEnabledExtensionNames[i])) vkr_log("[RED] [vkp] the game enables instance extension %s, which is not offered (continuing)", ci->ppEnabledExtensionNames[i]);
    if (!vkp_up()) return VK_ERROR_INITIALIZATION_FAILED;
    vkp_instance *I = calloc(1, sizeof *I); I->api = ai ? ai->apiVersion : VK_API_VERSION_1_0;
    *out = (VkInstance)(void *)I; return VK_SUCCESS;
}
VKP(vkDestroyInstance, OWN, void, VkInstance i, const VkAllocationCallbacks *a) { (void)a; free((void *)i); }   // the shared instance stays
// VK_EXT_debug_report: nothing is reported; the callback object is a token that is never called (as hle_vk.m: a game may call these without checking its lookups)
VKP(vkCreateDebugReportCallbackEXT, OWN, VkResult, VkInstance i, const VkDebugReportCallbackCreateInfoEXT *ci, const VkAllocationCallbacks *a, VkDebugReportCallbackEXT *out) {
    (void)i; (void)ci; (void)a; static _Atomic uint64_t next; *out = (VkDebugReportCallbackEXT)(uintptr_t)(0x1000 + ++next); return VK_SUCCESS;
}
VKP(vkDestroyDebugReportCallbackEXT, OWN, void, VkInstance i, VkDebugReportCallbackEXT cb, const VkAllocationCallbacks *a) { (void)i; (void)cb; (void)a; }
VKP(vkDebugReportMessageEXT, OWN, void, VkInstance i, VkDebugReportFlagsEXT f, VkDebugReportObjectTypeEXT t, uint64_t o, size_t loc, int32_t code, const char *layer, const char *msg) {
    (void)i; (void)f; (void)t; (void)o; (void)loc; (void)code; VKP_LOG("debug report from the game: %s: %s", layer ? layer : "-", msg ? msg : "-");
}
VKP(vkEnumeratePhysicalDevices, OWN, VkResult, VkInstance i, uint32_t *n, VkPhysicalDevice *p) {
    (void)i; if (!p) { *n = 1; return VK_SUCCESS; }
    if (!*n) return VK_INCOMPLETE;
    *n = 1; p[0] = (VkPhysicalDevice)(void *)&g_vkp_phys; return VK_SUCCESS;
}

// ---------- the physical device ----------
// Properties: the device's own limits (the guest aligns and sizes by them, and the driver enforces them), under the console's identity and API version; no sparse residency
static void phys_props(VkPhysicalDeviceProperties *p) {
    *p = g_vk.props;
    p->apiVersion = VK_API_VERSION_1_1; p->driverVersion = VK_MAKE_API_VERSION(0, 1, 0, 0); p->vendorID = 0x10de; p->deviceID = 0x92ba;
    p->deviceType = VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
    memset(p->deviceName, 0, sizeof p->deviceName); strncpy(p->deviceName, "NVIDIA Tegra X1 (nvgpu)", sizeof p->deviceName - 1);
    memset(&p->sparseProperties, 0, sizeof p->sparseProperties);
    if (!g_feat.multiViewport) p->limits.maxViewports = 1;
}
VKP(vkGetPhysicalDeviceProperties, OWN, void, VkPhysicalDevice pd, VkPhysicalDeviceProperties *p) { (void)pd; phys_props(p); }
// The guest's chain goes to the driver (subgroup sizes, driver properties: what the code will run on), then the core part is the layer's
VKP(vkGetPhysicalDeviceProperties2, OWN, void, VkPhysicalDevice pd, VkPhysicalDeviceProperties2 *p) {
    (void)pd; vkGetPhysicalDeviceProperties2(g_vk.phys, p); phys_props(&p->properties);
    for (VkBaseOutStructure *s = p->pNext; s; s = s->pNext)
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES_KHR) ((VkPhysicalDevicePushDescriptorPropertiesKHR *)(void *)s)->maxPushDescriptors = 0;
}
VKP(vkGetPhysicalDeviceFeatures, OWN, void, VkPhysicalDevice pd, VkPhysicalDeviceFeatures *f) { (void)pd; *f = g_feat; }
// Feature structures of the guest's chain: the layer answers the ones it reports, and the rest it knows are zeroed (their extensions are not reported, or are off on the
// shared device); a structure it does not know is left as the guest filled it, with a red line
#define VKP_FEATURE_STRUCTS(X) \
    X(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, VkPhysicalDeviceVulkan11Features) X(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, VkPhysicalDeviceVulkan12Features) \
    X(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, VkPhysicalDeviceVulkan13Features) X(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES, VkPhysicalDevice16BitStorageFeatures) \
    X(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES, VkPhysicalDevice8BitStorageFeatures) X(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES, VkPhysicalDeviceMultiviewFeatures) \
    X(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VARIABLE_POINTERS_FEATURES, VkPhysicalDeviceVariablePointersFeatures) X(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROTECTED_MEMORY_FEATURES, VkPhysicalDeviceProtectedMemoryFeatures) \
    X(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES, VkPhysicalDeviceSamplerYcbcrConversionFeatures) \
    X(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES, VkPhysicalDeviceShaderDrawParametersFeatures) \
    X(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES, VkPhysicalDeviceShaderFloat16Int8Features) \
    X(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES, VkPhysicalDeviceDescriptorIndexingFeatures) \
    X(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES, VkPhysicalDeviceScalarBlockLayoutFeatures) \
    X(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES, VkPhysicalDeviceTimelineSemaphoreFeatures) \
    X(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES, VkPhysicalDeviceHostQueryResetFeatures) \
    X(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES, VkPhysicalDeviceBufferDeviceAddressFeatures) \
    X(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT, VkPhysicalDeviceTransformFeedbackFeaturesEXT) \
    X(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT, VkPhysicalDeviceCustomBorderColorFeaturesEXT) \
    X(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INDEX_TYPE_UINT8_FEATURES_KHR, VkPhysicalDeviceIndexTypeUint8FeaturesKHR) \
    X(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT, VkPhysicalDeviceDepthClipEnableFeaturesEXT) \
    X(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT, VkPhysicalDeviceRobustness2FeaturesEXT)
static void feats_chain(void *pn) {
    for (VkBaseOutStructure *s = pn; s; s = s->pNext) {
        VkBaseOutStructure *next = s->pNext;
        switch ((int)s->sType) {
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT:   // core on the shared device (Vulkan 1.3): no feature to enable
            ((VkPhysicalDeviceExtendedDynamicStateFeaturesEXT *)(void *)s)->extendedDynamicState = VK_TRUE; break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_4444_FORMATS_FEATURES_EXT: {
            VkPhysicalDevice4444FormatsFeaturesEXT *x = (void *)s; x->formatA4R4G4B4 = x->formatA4B4G4R4 = g_4444 ? VK_TRUE : VK_FALSE; break;
        }
#define Z(st, T) case st: memset((uint8_t *)s + sizeof(VkBaseOutStructure), 0, sizeof(T) - sizeof(VkBaseOutStructure)); break;
        VKP_FEATURE_STRUCTS(Z)
#undef Z
        default: vkr_log("[RED] [vkp] feature structure %d is not known to the layer: left as the game filled it", (int)s->sType); break;
        }
        s->pNext = next;
    }
}
VKP(vkGetPhysicalDeviceFeatures2, OWN, void, VkPhysicalDevice pd, VkPhysicalDeviceFeatures2 *f) { (void)pd; f->features = g_feat; feats_chain(f->pNext); }
// The console's three memory types on one heap (what its games choose types by); each is a host memory type and a backing (vkp_mem.c)
const VkMemoryPropertyFlags vkp_gtype_flags[VKP_GTYPES] = {
    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT};
static void phys_mem(VkPhysicalDeviceMemoryProperties *m) {
    memset(m, 0, sizeof *m);
    m->memoryTypeCount = VKP_GTYPES;
    for (uint32_t i = 0; i < VKP_GTYPES; i++) m->memoryTypes[i] = (VkMemoryType){vkp_gtype_flags[i], 0};
    VkDeviceSize heap = 0;   // the device's largest device-local heap, at most the console's 3 GB a game budgets against
    for (uint32_t i = 0; i < g_vk.mem.memoryHeapCount; i++) if ((g_vk.mem.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && g_vk.mem.memoryHeaps[i].size > heap) heap = g_vk.mem.memoryHeaps[i].size;
    if (!heap || heap > 3ull << 30) heap = 3ull << 30;
    m->memoryHeapCount = 1; m->memoryHeaps[0] = (VkMemoryHeap){heap, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT};
}
VKP(vkGetPhysicalDeviceMemoryProperties, OWN, void, VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties *m) { (void)pd; phys_mem(m); }
VKP(vkGetPhysicalDeviceMemoryProperties2, OWN, void, VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties2 *m) { (void)pd; phys_mem(&m->memoryProperties); }
// One family, as the console's; its queues are all the shared device's one queue (submissions from them are serialized under the layer's queue lock)
enum { VKP_QUEUES = 16 };
VKP(vkGetPhysicalDeviceQueueFamilyProperties, OWN, void, VkPhysicalDevice pd, uint32_t *n, VkQueueFamilyProperties *p) {
    (void)pd; if (!p) { *n = 1; return; }
    if (!*n) return;
    uint32_t nq = 16; VkQueueFamilyProperties qp[16]; vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nq, qp);
    *n = 1; p[0] = (VkQueueFamilyProperties){VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT, VKP_QUEUES, qp[g_vk.qfam].timestampValidBits, qp[g_vk.qfam].minImageTransferGranularity};
}
// Formats: the device's own answers (a BC format on a device without BC says so: decoding on upload is not written, VKPASS.md)
VKP(vkGetPhysicalDeviceFormatProperties, PASS, void, VkPhysicalDevice pd, VkFormat format, VkFormatProperties *p) {
    (void)pd; VP.vkGetPhysicalDeviceFormatProperties(g_vk.phys, format, p);
}
VKPB(vkGetPhysicalDeviceImageFormatProperties, PASS, VkResult, VkPhysicalDevice pd, VkFormat format, VkImageType type, VkImageTiling tiling, VkImageUsageFlags usage,
     VkImageCreateFlags flags, VkImageFormatProperties *p) {
    (void)pd; return VP.vkGetPhysicalDeviceImageFormatProperties(g_vk.phys, format, type, tiling, usage, flags, p);
}
VKP_WHY(vkGetPhysicalDeviceImageFormatProperties2, "external memory handle types are refused (the layer imports none of the guest's)")
VKPB(vkGetPhysicalDeviceImageFormatProperties2, PARTIAL, VkResult, VkPhysicalDevice pd, const VkPhysicalDeviceImageFormatInfo2 *i, VkImageFormatProperties2 *p) {
    (void)pd;
    for (const VkBaseInStructure *x = i->pNext; x; x = x->pNext)
        if (x->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO && ((const VkPhysicalDeviceExternalImageFormatInfo *)(const void *)x)->handleType) {
            memset(&p->imageFormatProperties, 0, sizeof p->imageFormatProperties); return VK_ERROR_FORMAT_NOT_SUPPORTED;
        }
    return VP.vkGetPhysicalDeviceImageFormatProperties2(g_vk.phys, i, p);
}
VKP(vkGetImageSparseMemoryRequirements, OWN, void, VkDevice d, VkImage i, uint32_t *n, VkSparseImageMemoryRequirements *r) { (void)d; (void)i; (void)r; *n = 0; }   // no sparse residency reported

// ---------- the device ----------
VKP(vkEnumerateDeviceLayerProperties, OWN, VkResult, VkPhysicalDevice pd, uint32_t *n, VkLayerProperties *p) { (void)pd; (void)p; *n = 0; return VK_SUCCESS; }
VKP(vkEnumerateDeviceExtensionProperties, OWN, VkResult, VkPhysicalDevice pd, const char *layer, uint32_t *n, VkExtensionProperties *p) {
    (void)pd; if (layer) { *n = 0; return VK_ERROR_LAYER_NOT_PRESENT; }
    return fill_names(k_dev_ext, dev_ext_count(), n, p, NULL);
}
// What the guest asks for is checked against what it was told: a feature or extension it was not offered gets a red line and the device is made all the same (the console's
// games enable what the console has without always asking; a call that needs it then reaches the driver as it is)
static void check_feats(const VkPhysicalDeviceFeatures *want) {
    for (size_t i = 0; i < sizeof k_feats / sizeof *k_feats; i++)
        if (*FEAT_AT(want, &k_feats[i]) && !*FEAT_AT(&g_feat, &k_feats[i])) vkr_log("[RED] [vkp] the game enables feature %s, which is not on (continuing without it)", k_feats[i].name);
}
VKP_WHY(vkCreateDevice, "no device of its own: the shared device (vkr's); features and extensions it lacks are dropped with a red line, not refused")
VKPB(vkCreateDevice, PARTIAL, VkResult, VkPhysicalDevice pd, const VkDeviceCreateInfo *ci, const VkAllocationCallbacks *a, VkDevice *out) {
    (void)pd; (void)a;
    if (!vkp_up()) return VK_ERROR_INITIALIZATION_FAILED;
    vkp_device *D = calloc(1, sizeof *D); D->h = g_vk.dev;
    uint32_t nq = 0;
    for (uint32_t i = 0; i < ci->queueCreateInfoCount; i++) {
        nq += ci->pQueueCreateInfos[i].queueCount;
        if (ci->pQueueCreateInfos[i].queueFamilyIndex) vkr_log("[RED] [vkp] the game asks for queue family %u: there is one", ci->pQueueCreateInfos[i].queueFamilyIndex);
    }
    if (ci->pEnabledFeatures) D->asked = *ci->pEnabledFeatures;
    for (const VkBaseInStructure *s = ci->pNext; s; s = s->pNext)
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) D->asked = ((const VkPhysicalDeviceFeatures2 *)(const void *)s)->features;
    check_feats(&D->asked);
    for (uint32_t i = 0; i < ci->enabledExtensionCount; i++)
        if (!in_names(k_dev_ext, dev_ext_count(), ci->ppEnabledExtensionNames[i])) vkr_log("[RED] [vkp] the game enables device extension %s, which is not offered (continuing)", ci->ppEnabledExtensionNames[i]);
    VKP_LOG("CreateDevice on %s: %u queues, %u extensions; memory backing %s", g_vk.props.deviceName, nq, ci->enabledExtensionCount, vkp_mem_import_ready() ? "import" : "copy");
    *out = (VkDevice)(void *)D; return VK_SUCCESS;
}
VKP(vkDestroyDevice, OWN, void, VkDevice d, const VkAllocationCallbacks *a) { (void)a; free((void *)d); }   // the shared device stays
static vkp_queue g_queues[VKP_QUEUES];
VKP(vkGetDeviceQueue, OWN, void, VkDevice d, uint32_t fam, uint32_t idx, VkQueue *q) {
    (void)d; if (fam || idx >= VKP_QUEUES) { *q = VK_NULL_HANDLE; return; }
    vkp_queue *Q = &g_queues[idx]; Q->h = g_vk.queue; Q->family = fam; Q->index = idx;
    *q = (VkQueue)(void *)Q;
}
VKP(vkGetDeviceQueue2, OWN, void, VkDevice d, const VkDeviceQueueInfo2 *i, VkQueue *q) {
    if (i->flags) { *q = VK_NULL_HANDLE; return; }   // no protected queues
    h_vkGetDeviceQueue(d, i->queueFamilyIndex, i->queueIndex, q);
}

// ---------- lookup by name: the host's import table (every guest entry point this layer registers), a name ending in KHR also without it (promoted to core) ----------
static void *vk_lookup(const char *name) {
    static const hle_ent *sec; static unsigned long sz;
    if (!name || strncmp(name, "vk", 2)) return NULL;
    if (!sec) sec = (const hle_ent *)getsectiondata(DM_HOST_IMAGE, "__DATA", "swhle", &sz);
    void *fn = NULL; size_t n = strlen(name);
    for (int pass = 0; pass < 2 && !fn; pass++) {
        size_t len = pass ? n - 3 : n;
        if (pass && (n < 4 || strcmp(name + n - 3, "KHR"))) break;
        for (unsigned long i = 0; i < sz / sizeof *sec && !fn; i++) if (!strncmp(sec[i].name, name, len) && !sec[i].name[len]) fn = sec[i].fn;
    }
    static const char *seen[512]; static int nseen; static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mu);
    int known = 0; for (int i = 0; i < nseen; i++) if (!strcmp(seen[i], name)) { known = 1; break; }
    if (!known && nseen < 512) { seen[nseen++] = strdup(name); if (!fn || g_vkp_log) VKP_LOG("lookup %s -> %s", name, fn ? "the pass-through" : "none (returns null)"); }
    pthread_mutex_unlock(&mu);
    return fn;
}
VKP(vkGetInstanceProcAddr, OWN, PFN_vkVoidFunction, VkInstance i, const char *name) { (void)i; return (PFN_vkVoidFunction)vk_lookup(name); }
VKP(vkGetDeviceProcAddr, OWN, PFN_vkVoidFunction, VkDevice d, const char *name) { (void)d; return (PFN_vkVoidFunction)vk_lookup(name); }
