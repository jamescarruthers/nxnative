// vk_features: what the Vulkan driver reports, one "name<TAB>value" line each, for the NVN -> Vulkan
// design on Android (Adreno 740 / Snapdragon 8 Gen 2 with Qualcomm's driver or Turnip).
// Usage: vk_features [device-index]   (default 0). Exit 1 when there is no Vulkan instance or device.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#define B(x) ((x) ? 1 : 0)

static VkExtensionProperties *g_ext;
static uint32_t g_next;

static int has_ext(const char *name) {
    for (uint32_t i = 0; i < g_next; i++) if (!strcmp(g_ext[i].extensionName, name)) return 1;
    return 0;
}

static void ver(const char *name, uint32_t v) {
    printf("%s\t%u.%u.%u\n", name, VK_API_VERSION_MAJOR(v), VK_API_VERSION_MINOR(v), VK_API_VERSION_PATCH(v));
}

#define F(s, f) printf("feature.%s\t%d\n", #f, B((s).f))
#define F2(p, s, f) printf("%s.%s\t%d\n", p, #f, B((s).f))
#define LU(f) printf("limit.%s\t%u\n", #f, (unsigned)lim->f)
#define LL(f) printf("limit.%s\t%llu\n", #f, (unsigned long long)lim->f)
#define LF(f) printf("limit.%s\t%g\n", #f, (double)lim->f)

typedef struct { VkFormat f; const char *n; } fmt_t;
#define FM(x) { VK_FORMAT_##x, #x }
static const fmt_t g_fmts[] = {
    FM(D24_UNORM_S8_UINT), FM(X8_D24_UNORM_PACK32), FM(D32_SFLOAT_S8_UINT), FM(D32_SFLOAT), FM(D16_UNORM), FM(S8_UINT),
    FM(BC1_RGB_UNORM_BLOCK), FM(BC1_RGB_SRGB_BLOCK), FM(BC1_RGBA_UNORM_BLOCK), FM(BC1_RGBA_SRGB_BLOCK),
    FM(BC2_UNORM_BLOCK), FM(BC2_SRGB_BLOCK), FM(BC3_UNORM_BLOCK), FM(BC3_SRGB_BLOCK),
    FM(BC4_UNORM_BLOCK), FM(BC4_SNORM_BLOCK), FM(BC5_UNORM_BLOCK), FM(BC5_SNORM_BLOCK),
    FM(BC6H_UFLOAT_BLOCK), FM(BC6H_SFLOAT_BLOCK), FM(BC7_UNORM_BLOCK), FM(BC7_SRGB_BLOCK),
    FM(ASTC_4x4_UNORM_BLOCK), FM(ASTC_4x4_SRGB_BLOCK), FM(ASTC_5x4_UNORM_BLOCK), FM(ASTC_5x4_SRGB_BLOCK),
    FM(ASTC_5x5_UNORM_BLOCK), FM(ASTC_5x5_SRGB_BLOCK), FM(ASTC_6x5_UNORM_BLOCK), FM(ASTC_6x5_SRGB_BLOCK),
    FM(ASTC_6x6_UNORM_BLOCK), FM(ASTC_6x6_SRGB_BLOCK), FM(ASTC_8x5_UNORM_BLOCK), FM(ASTC_8x5_SRGB_BLOCK),
    FM(ASTC_8x6_UNORM_BLOCK), FM(ASTC_8x6_SRGB_BLOCK), FM(ASTC_8x8_UNORM_BLOCK), FM(ASTC_8x8_SRGB_BLOCK),
    FM(ASTC_10x5_UNORM_BLOCK), FM(ASTC_10x5_SRGB_BLOCK), FM(ASTC_10x6_UNORM_BLOCK), FM(ASTC_10x6_SRGB_BLOCK),
    FM(ASTC_10x8_UNORM_BLOCK), FM(ASTC_10x8_SRGB_BLOCK), FM(ASTC_10x10_UNORM_BLOCK), FM(ASTC_10x10_SRGB_BLOCK),
    FM(ASTC_12x10_UNORM_BLOCK), FM(ASTC_12x10_SRGB_BLOCK), FM(ASTC_12x12_UNORM_BLOCK), FM(ASTC_12x12_SRGB_BLOCK),
    FM(B5G6R5_UNORM_PACK16), FM(R5G6B5_UNORM_PACK16), FM(A1R5G5B5_UNORM_PACK16), FM(R5G5B5A1_UNORM_PACK16),
    FM(R4G4B4A4_UNORM_PACK16), FM(B4G4R4A4_UNORM_PACK16), FM(A4R4G4B4_UNORM_PACK16), FM(A4B4G4R4_UNORM_PACK16),
    FM(B10G11R11_UFLOAT_PACK32), FM(E5B9G9R9_UFLOAT_PACK32), FM(A2B10G10R10_UNORM_PACK32), FM(A2B10G10R10_UINT_PACK32),
    FM(A2R10G10B10_UNORM_PACK32), FM(R16G16B16A16_SFLOAT), FM(R32G32B32A32_SFLOAT), FM(R8G8B8A8_UNORM), FM(R8G8B8A8_SRGB),
    FM(B8G8R8A8_UNORM), FM(B8G8R8A8_SRGB), FM(R16G16B16A16_UNORM), FM(R16G16B16A16_SNORM), FM(R32G32B32_SFLOAT),
    FM(R16G16B16_SFLOAT), FM(R8G8B8_UNORM),
};

static void flags(char *out, size_t n, VkFormatFeatureFlags f, int buffer) {
    out[0] = 0;
    struct { VkFormatFeatureFlags b; const char *n; } t_img[] = {
        { VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT, "sampled" },
        { VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT, "linear" },
        { VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT, "color" },
        { VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT, "blend" },
        { VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT, "depth" },
        { VK_FORMAT_FEATURE_BLIT_SRC_BIT, "blit_src" },
        { VK_FORMAT_FEATURE_BLIT_DST_BIT, "blit_dst" },
        { VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT, "storage" },
        { VK_FORMAT_FEATURE_STORAGE_IMAGE_ATOMIC_BIT, "storage_atomic" },
    }, t_buf[] = {
        { VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT, "vertex" },
        { VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT, "uniform_texel" },
        { VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT, "storage_texel" },
    };
    size_t cnt = buffer ? sizeof t_buf / sizeof t_buf[0] : sizeof t_img / sizeof t_img[0];
    for (size_t i = 0; i < cnt; i++) {
        VkFormatFeatureFlags b = buffer ? t_buf[i].b : t_img[i].b;
        if (!(f & b)) continue;
        size_t l = strlen(out);
        snprintf(out + l, n - l, "%s%s", l ? "," : "", buffer ? t_buf[i].n : t_img[i].n);
    }
    if (!out[0]) snprintf(out, n, "none");
}

int main(int argc, char **argv) {
    uint32_t want = argc > 1 ? (uint32_t)atoi(argv[1]) : 0;
    uint32_t iver = VK_API_VERSION_1_0;
    PFN_vkEnumerateInstanceVersion eiv = (PFN_vkEnumerateInstanceVersion)vkGetInstanceProcAddr(NULL, "vkEnumerateInstanceVersion");
    if (eiv) eiv(&iver);
    ver("instance_version", iver);

    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "vk_features",
                              .apiVersion = iver >= VK_API_VERSION_1_3 ? VK_API_VERSION_1_3 : iver };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkInstance inst;
    VkResult r = vkCreateInstance(&ici, NULL, &inst);
    if (r) { printf("error\tvkCreateInstance %d\n", r); return 1; }
    uint32_t nd = 0;
    vkEnumeratePhysicalDevices(inst, &nd, NULL);
    printf("physical_devices\t%u\n", nd);
    if (!nd || want >= nd) { printf("error\tno device %u\n", want); return 1; }
    VkPhysicalDevice *devs = calloc(nd, sizeof *devs);
    vkEnumeratePhysicalDevices(inst, &nd, devs);
    VkPhysicalDevice pd = devs[want];

    vkEnumerateDeviceExtensionProperties(pd, NULL, &g_next, NULL);
    g_ext = calloc(g_next ? g_next : 1, sizeof *g_ext);
    vkEnumerateDeviceExtensionProperties(pd, NULL, &g_next, g_ext);

    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(pd, &props);
    uint32_t dv = props.apiVersion;
    ver("api_version", dv);
    printf("driver_version_raw\t0x%08x\n", props.driverVersion);
    printf("vendor_id\t0x%04x\n", props.vendorID);
    printf("device_id\t0x%08x\n", props.deviceID);
    printf("device_name\t%s\n", props.deviceName);
    printf("device_type\t%d\n", props.deviceType);

    // properties2: driver, transform feedback, subgroup
    VkPhysicalDeviceDriverProperties drv = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES };
    VkPhysicalDeviceTransformFeedbackPropertiesEXT xfbp = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_PROPERTIES_EXT };
    VkPhysicalDeviceSubgroupProperties sgp = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES };
    VkPhysicalDeviceExternalMemoryHostPropertiesEXT emh = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT };
    VkPhysicalDeviceProperties2 p2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &sgp };
    void **tail = &sgp.pNext;
    int have_drv = dv >= VK_API_VERSION_1_2 || has_ext(VK_KHR_DRIVER_PROPERTIES_EXTENSION_NAME);
    if (have_drv) { *tail = &drv; tail = &drv.pNext; }
    if (has_ext(VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME)) { *tail = &xfbp; tail = &xfbp.pNext; }
    if (has_ext(VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME)) { *tail = &emh; tail = &emh.pNext; }
    PFN_vkGetPhysicalDeviceProperties2 gp2 = (PFN_vkGetPhysicalDeviceProperties2)vkGetInstanceProcAddr(inst, "vkGetPhysicalDeviceProperties2");
    if (gp2 && dv >= VK_API_VERSION_1_1) {
        gp2(pd, &p2);
        if (have_drv) {
            printf("driver_id\t%d\n", drv.driverID);
            printf("driver_name\t%s\n", drv.driverName);
            printf("driver_info\t%s\n", drv.driverInfo);
            printf("conformance_version\t%u.%u.%u.%u\n", drv.conformanceVersion.major, drv.conformanceVersion.minor,
                   drv.conformanceVersion.subminor, drv.conformanceVersion.patch);
        }
        printf("subgroup_size\t%u\n", sgp.subgroupSize);
        printf("subgroup_stages\t0x%x\n", sgp.supportedStages);
        printf("subgroup_ops\t0x%x\n", sgp.supportedOperations);
        if (has_ext(VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME))
            printf("limit.minImportedHostPointerAlignment\t%llu\n", (unsigned long long)emh.minImportedHostPointerAlignment);
        if (has_ext(VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME)) {
            const char *p = "xfb_limit";
            printf("%s.maxTransformFeedbackStreams\t%u\n", p, xfbp.maxTransformFeedbackStreams);
            printf("%s.maxTransformFeedbackBuffers\t%u\n", p, xfbp.maxTransformFeedbackBuffers);
            printf("%s.maxTransformFeedbackBufferSize\t%llu\n", p, (unsigned long long)xfbp.maxTransformFeedbackBufferSize);
            printf("%s.maxTransformFeedbackStreamDataSize\t%u\n", p, xfbp.maxTransformFeedbackStreamDataSize);
            printf("%s.maxTransformFeedbackBufferDataSize\t%u\n", p, xfbp.maxTransformFeedbackBufferDataSize);
            printf("%s.maxTransformFeedbackBufferDataStride\t%u\n", p, xfbp.maxTransformFeedbackBufferDataStride);
            F2(p, xfbp, transformFeedbackQueries); F2(p, xfbp, transformFeedbackStreamsLinesTriangles);
            F2(p, xfbp, transformFeedbackRasterizationStreamSelect); F2(p, xfbp, transformFeedbackDraw);
        }
    }

    // features
    VkPhysicalDeviceFeatures f;
    vkGetPhysicalDeviceFeatures(pd, &f);
    F(f, geometryShader); F(f, tessellationShader); F(f, logicOp); F(f, depthClamp); F(f, depthBiasClamp);
    F(f, dualSrcBlend); F(f, multiDrawIndirect); F(f, drawIndirectFirstInstance); F(f, samplerAnisotropy);
    F(f, textureCompressionBC); F(f, textureCompressionASTC_LDR); F(f, textureCompressionETC2); F(f, independentBlend);
    F(f, imageCubeArray); F(f, fillModeNonSolid); F(f, wideLines); F(f, largePoints); F(f, multiViewport);
    F(f, shaderClipDistance); F(f, shaderCullDistance); F(f, sparseBinding); F(f, sparseResidencyBuffer);
    F(f, sparseResidencyImage2D); F(f, shaderStorageImageExtendedFormats); F(f, fragmentStoresAndAtomics);
    F(f, vertexPipelineStoresAndAtomics); F(f, occlusionQueryPrecise); F(f, robustBufferAccess); F(f, depthBounds);
    F(f, shaderFloat64); F(f, shaderInt64); F(f, shaderInt16); F(f, sampleRateShading); F(f, pipelineStatisticsQuery);
    F(f, shaderStorageImageReadWithoutFormat); F(f, shaderStorageImageWriteWithoutFormat); F(f, variableMultisampleRate);

    VkPhysicalDeviceVulkan11Features f11 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES };
    VkPhysicalDeviceVulkan12Features f12 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
    VkPhysicalDeviceVulkan13Features f13 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    VkPhysicalDeviceTransformFeedbackFeaturesEXT xfb = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT };
    VkPhysicalDeviceCustomBorderColorFeaturesEXT cbc = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT };
    VkPhysicalDeviceExtendedDynamicState2FeaturesEXT eds2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT };
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT eds3 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT };
    VkPhysicalDeviceRobustness2FeaturesEXT rb2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT };
    VkPhysicalDeviceProvokingVertexFeaturesEXT pv = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT };
    VkPhysicalDeviceLineRasterizationFeaturesEXT lr = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LINE_RASTERIZATION_FEATURES_EXT };
    VkPhysicalDeviceDepthClipControlFeaturesEXT dcc = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT };
    VkPhysicalDeviceDepthClipEnableFeaturesEXT dce = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT };
    VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT vids = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT };
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gpl = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT };
    VkPhysicalDevicePrimitiveTopologyListRestartFeaturesEXT ptlr = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIMITIVE_TOPOLOGY_LIST_RESTART_FEATURES_EXT };
    VkPhysicalDeviceConditionalRenderingFeaturesEXT cr = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CONDITIONAL_RENDERING_FEATURES_EXT };
    VkPhysicalDeviceFeatures2 f2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
    tail = &f2.pNext;
#define CHAIN(cond, s) do { if (cond) { *tail = &(s); tail = &(s).pNext; } } while (0)
    CHAIN(dv >= VK_API_VERSION_1_2, f11);
    CHAIN(dv >= VK_API_VERSION_1_2, f12);
    CHAIN(dv >= VK_API_VERSION_1_3, f13);
    CHAIN(has_ext(VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME), xfb);
    CHAIN(has_ext(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME), cbc);
    CHAIN(has_ext(VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME), eds2);
    CHAIN(has_ext(VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME), eds3);
    CHAIN(has_ext(VK_EXT_ROBUSTNESS_2_EXTENSION_NAME), rb2);
    CHAIN(has_ext(VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME), pv);
    CHAIN(has_ext(VK_EXT_LINE_RASTERIZATION_EXTENSION_NAME), lr);
    CHAIN(has_ext(VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME), dcc);
    CHAIN(has_ext(VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME), dce);
    CHAIN(has_ext(VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME), vids);
    CHAIN(has_ext(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME), gpl);
    CHAIN(has_ext(VK_EXT_PRIMITIVE_TOPOLOGY_LIST_RESTART_EXTENSION_NAME), ptlr);
    CHAIN(has_ext(VK_EXT_CONDITIONAL_RENDERING_EXTENSION_NAME), cr);
    PFN_vkGetPhysicalDeviceFeatures2 gf2 = (PFN_vkGetPhysicalDeviceFeatures2)vkGetInstanceProcAddr(inst, "vkGetPhysicalDeviceFeatures2");
    if (gf2 && dv >= VK_API_VERSION_1_1) {
        gf2(pd, &f2);
        if (dv >= VK_API_VERSION_1_2) {
            const char *p = "vk11";
            F2(p, f11, storageBuffer16BitAccess); F2(p, f11, multiview); F2(p, f11, shaderDrawParameters); F2(p, f11, samplerYcbcrConversion);
            p = "vk12";
            F2(p, f12, samplerMirrorClampToEdge); F2(p, f12, drawIndirectCount); F2(p, f12, storageBuffer8BitAccess);
            F2(p, f12, shaderFloat16); F2(p, f12, shaderInt8); F2(p, f12, descriptorIndexing);
            F2(p, f12, runtimeDescriptorArray); F2(p, f12, descriptorBindingPartiallyBound);
            F2(p, f12, descriptorBindingVariableDescriptorCount);
            F2(p, f12, descriptorBindingSampledImageUpdateAfterBind); F2(p, f12, descriptorBindingStorageImageUpdateAfterBind);
            F2(p, f12, descriptorBindingStorageBufferUpdateAfterBind); F2(p, f12, descriptorBindingUniformBufferUpdateAfterBind);
            F2(p, f12, descriptorBindingUpdateUnusedWhilePending);
            F2(p, f12, shaderSampledImageArrayNonUniformIndexing); F2(p, f12, shaderStorageBufferArrayNonUniformIndexing);
            F2(p, f12, samplerFilterMinmax); F2(p, f12, scalarBlockLayout); F2(p, f12, imagelessFramebuffer);
            F2(p, f12, uniformBufferStandardLayout); F2(p, f12, separateDepthStencilLayouts); F2(p, f12, hostQueryReset);
            F2(p, f12, timelineSemaphore); F2(p, f12, bufferDeviceAddress); F2(p, f12, bufferDeviceAddressCaptureReplay);
            F2(p, f12, vulkanMemoryModel); F2(p, f12, shaderOutputViewportIndex); F2(p, f12, shaderOutputLayer);
        }
        if (dv >= VK_API_VERSION_1_3) {
            const char *p = "vk13";
            F2(p, f13, robustImageAccess); F2(p, f13, pipelineCreationCacheControl); F2(p, f13, synchronization2);
            F2(p, f13, textureCompressionASTC_HDR); F2(p, f13, dynamicRendering); F2(p, f13, maintenance4);
            F2(p, f13, shaderDemoteToHelperInvocation); F2(p, f13, subgroupSizeControl); F2(p, f13, inlineUniformBlock);
        }
        if (xfb.sType && has_ext(VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME)) { F2("xfb", xfb, transformFeedback); F2("xfb", xfb, geometryStreams); }
        if (has_ext(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME)) { F2("cbc", cbc, customBorderColors); F2("cbc", cbc, customBorderColorWithoutFormat); }
        if (has_ext(VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME)) {
            F2("eds2", eds2, extendedDynamicState2); F2("eds2", eds2, extendedDynamicState2LogicOp); F2("eds2", eds2, extendedDynamicState2PatchControlPoints);
        }
        if (has_ext(VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME)) {
            const char *p = "eds3";
            F2(p, eds3, extendedDynamicState3DepthClampEnable); F2(p, eds3, extendedDynamicState3PolygonMode);
            F2(p, eds3, extendedDynamicState3LogicOpEnable); F2(p, eds3, extendedDynamicState3ColorBlendEnable);
            F2(p, eds3, extendedDynamicState3ColorBlendEquation); F2(p, eds3, extendedDynamicState3ColorWriteMask);
            F2(p, eds3, extendedDynamicState3DepthClipEnable); F2(p, eds3, extendedDynamicState3ProvokingVertexMode);
            F2(p, eds3, extendedDynamicState3LineRasterizationMode); F2(p, eds3, extendedDynamicState3AlphaToCoverageEnable);
            F2(p, eds3, extendedDynamicState3RasterizationSamples); F2(p, eds3, extendedDynamicState3DepthClipNegativeOneToOne);
        }
        if (has_ext(VK_EXT_ROBUSTNESS_2_EXTENSION_NAME)) { F2("rb2", rb2, robustBufferAccess2); F2("rb2", rb2, robustImageAccess2); F2("rb2", rb2, nullDescriptor); }
        if (has_ext(VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME)) F2("pv", pv, provokingVertexLast);
        if (has_ext(VK_EXT_LINE_RASTERIZATION_EXTENSION_NAME)) {
            F2("lr", lr, rectangularLines); F2("lr", lr, bresenhamLines); F2("lr", lr, smoothLines); F2("lr", lr, stippledRectangularLines);
        }
        if (has_ext(VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME)) F2("dcc", dcc, depthClipControl);
        if (has_ext(VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME)) F2("dce", dce, depthClipEnable);
        if (has_ext(VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME)) F2("vids", vids, vertexInputDynamicState);
        if (has_ext(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME)) F2("gpl", gpl, graphicsPipelineLibrary);
        if (has_ext(VK_EXT_PRIMITIVE_TOPOLOGY_LIST_RESTART_EXTENSION_NAME)) {
            F2("ptlr", ptlr, primitiveTopologyListRestart); F2("ptlr", ptlr, primitiveTopologyPatchListRestart);
        }
        if (has_ext(VK_EXT_CONDITIONAL_RENDERING_EXTENSION_NAME)) { F2("cr", cr, conditionalRendering); F2("cr", cr, inheritedConditionalRendering); }
    }

    static const char *exts[] = {
        "VK_EXT_transform_feedback", "VK_EXT_depth_clip_control", "VK_EXT_depth_clip_enable",
        "VK_EXT_extended_dynamic_state", "VK_EXT_extended_dynamic_state2", "VK_EXT_extended_dynamic_state3",
        "VK_EXT_custom_border_color", "VK_EXT_provoking_vertex", "VK_EXT_line_rasterization", "VK_KHR_line_rasterization",
        "VK_EXT_conditional_rendering", "VK_EXT_primitive_topology_list_restart", "VK_EXT_4444_formats",
        "VK_EXT_external_memory_host", "VK_ANDROID_external_memory_android_hardware_buffer",
        "VK_KHR_ray_query", "VK_KHR_acceleration_structure", "VK_KHR_ray_tracing_pipeline", "VK_EXT_mesh_shader",
        "VK_GOOGLE_display_timing", "VK_EXT_swapchain_colorspace", "VK_KHR_push_descriptor", "VK_EXT_robustness2",
        "VK_EXT_shader_stencil_export", "VK_EXT_vertex_input_dynamic_state", "VK_EXT_color_write_enable",
        "VK_EXT_texel_buffer_alignment", "VK_EXT_image_view_min_lod", "VK_EXT_graphics_pipeline_library",
        "VK_KHR_driver_properties", "VK_EXT_index_type_uint8", "VK_KHR_index_type_uint8", "VK_EXT_shader_viewport_index_layer",
        "VK_EXT_sampler_filter_minmax", "VK_EXT_descriptor_buffer", "VK_KHR_maintenance5", "VK_EXT_attachment_feedback_loop_layout",
    };
    for (size_t i = 0; i < sizeof exts / sizeof exts[0]; i++) printf("ext.%s\t%d\n", exts[i], has_ext(exts[i]));
    // VK_EXT_swapchain_colorspace is an instance extension: report it there too.
    uint32_t nie = 0;
    vkEnumerateInstanceExtensionProperties(NULL, &nie, NULL);
    VkExtensionProperties *ie = calloc(nie ? nie : 1, sizeof *ie);
    vkEnumerateInstanceExtensionProperties(NULL, &nie, ie);
    int scs = 0;
    for (uint32_t i = 0; i < nie; i++) if (!strcmp(ie[i].extensionName, "VK_EXT_swapchain_colorspace")) scs = 1;
    printf("instance_ext.VK_EXT_swapchain_colorspace\t%d\n", scs);

    for (size_t i = 0; i < sizeof g_fmts / sizeof g_fmts[0]; i++) {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(pd, g_fmts[i].f, &fp);
        char a[256], b[128];
        flags(a, sizeof a, fp.optimalTilingFeatures, 0);
        flags(b, sizeof b, fp.bufferFeatures, 1);
        printf("format.%s\t%s\tbuffer:%s\n", g_fmts[i].n, a, b);
    }

    const VkPhysicalDeviceLimits *lim = &props.limits;
    LU(maxImageDimension2D); LU(maxImageDimension3D); LU(maxImageArrayLayers); LU(maxTexelBufferElements);
    LU(maxUniformBufferRange); LU(maxStorageBufferRange); LU(maxPushConstantsSize);
    LU(maxPerStageDescriptorSamplers); LU(maxPerStageDescriptorUniformBuffers); LU(maxPerStageDescriptorStorageBuffers);
    LU(maxPerStageDescriptorSampledImages); LU(maxPerStageDescriptorStorageImages); LU(maxPerStageResources);
    LU(maxDescriptorSetSamplers); LU(maxDescriptorSetSampledImages); LU(maxDescriptorSetUniformBuffers);
    LU(maxDescriptorSetStorageBuffers); LU(maxBoundDescriptorSets);
    LL(minUniformBufferOffsetAlignment); LL(minStorageBufferOffsetAlignment); LL(minTexelBufferOffsetAlignment);
    LU(maxVertexInputAttributes); LU(maxVertexInputBindings); LU(maxVertexInputAttributeOffset); LU(maxVertexInputBindingStride);
    LU(maxColorAttachments); LU(maxFragmentOutputAttachments); LU(maxFragmentDualSrcAttachments);
    LU(maxTessellationGenerationLevel); LU(maxTessellationPatchSize);
    LU(maxGeometryOutputVertices); LU(maxGeometryShaderInvocations); LU(maxGeometryTotalOutputComponents);
    LU(maxDrawIndirectCount); LF(maxSamplerAnisotropy); LF(maxSamplerLodBias); LU(maxViewports);
    LU(maxClipDistances); LU(maxCullDistances); LU(maxComputeSharedMemorySize); LU(maxComputeWorkGroupInvocations);
    LF(timestampPeriod); LL(nonCoherentAtomSize); LL(bufferImageGranularity); LL(optimalBufferCopyOffsetAlignment);
    LU(maxMemoryAllocationCount); LU(maxSamplerAllocationCount);
    printf("limit.framebufferColorSampleCounts\t0x%x\n", lim->framebufferColorSampleCounts);
    printf("limit.framebufferDepthSampleCounts\t0x%x\n", lim->framebufferDepthSampleCounts);

    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    for (uint32_t i = 0; i < mp.memoryHeapCount; i++)
        printf("memory_heap.%u\t%llu MiB\tflags 0x%x\n", i, (unsigned long long)(mp.memoryHeaps[i].size >> 20), mp.memoryHeaps[i].flags);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        VkMemoryPropertyFlags t = mp.memoryTypes[i].propertyFlags;
        printf("memory_type.%u\theap %u\t%s%s%s%s%s\n", i, mp.memoryTypes[i].heapIndex,
               t & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ? "device_local " : "",
               t & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT ? "host_visible " : "",
               t & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT ? "host_coherent " : "",
               t & VK_MEMORY_PROPERTY_HOST_CACHED_BIT ? "host_cached " : "",
               t & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT ? "lazily_allocated" : "");
    }

    printf("device_extensions\t%u\n", g_next);
    for (uint32_t i = 0; i < g_next; i++) printf("device_extension\t%s\t%u\n", g_ext[i].extensionName, g_ext[i].specVersion);
    vkDestroyInstance(inst, NULL);
    return 0;
}
