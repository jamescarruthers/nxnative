// The Vulkan shader library ABI: what the offline Vulkan output of the translation chain (dm/gfx/tools/dmsh_spv.py) and a Vulkan replay must agree on, beyond the NVN layout
// both backends share (dmsh_abi.h: the c0 / c2 driver tables, the extra banks and the binding kinds, which the Vulkan reflection uses unchanged).
// Read by dmsh_spv.py through dmsh_abi.parse, so the same strict form as dmsh_abi.h: comment lines, #pragma once and "#define DMSH_<NAME> <value>" with a hex or decimal integer
// or a "string", and an optional // comment. Part of the Vulkan chain version (dmsh_spv.py VK_FILES, DMSH_VK_CHAIN in dmsh_vk_chain.h), not of DMSH_CHAIN: the Metal libraries do
// not depend on it. The format is written down in docs/reference/shaders.md, "Vulkan output of the translation chain".
#pragma once

#define DMSH_VK_FORMAT 1                 // the reflection's "vk_format": a replay refuses another
#define DMSH_VK_DIR "v-"                 // the library folder <out>/v-<DMSH_CHAIN>-<DMSH_VK_CHAIN>/ and its image <out>/v-<DMSH_CHAIN>-<DMSH_VK_CHAIN>.img (dm/tools/shader_lib.py format)
#define DMSH_VK_SPV ".spv"               // <key>_v.spv: the SPIR-V module of a shader (one entry point "main")
#define DMSH_VK_JSON ".json"             // <key>_v.json: its reflection
#define DMSH_VK_SUFFIX "_v"              // the suffix of both after the shader key
#define DMSH_VK_TARGET_ENV "vulkan1.1"   // what spirv-val validates every module against (SPIR-V 1.3, the translator's version)

// Specialization constants. One module serves both NVN depth modes (nvnDeviceSetDepthMode): with DMSH_VK_SPEC_DEPTH_GL false, z goes out as the game wrote it (NVN near = 0, or
// near = -w on a device with VK_EXT_depth_clip_control and negativeOneToOne); true adds the GL rewrite z' = fma(z, 0.5, w * 0.5) (the arithmetic of dmsh_entry.vs_depth and of
// Ryujinx) at every return of the entry point (vertex, tessellation evaluation) and before every vertex a geometry shader emits. Only the last stage before the rasterizer may take true
#define DMSH_VK_SPEC_DEPTH_GL 0          // bool, default false
// The alpha test (ColorStateSetAlphaTest, SetAlphaRef; dmsh_alpha.py on Metal): a pixel module whose colour 0 is a float vec4 compares its alpha, at every return of the entry point,
// with the reference and kills the fragment when the comparison fails. The compare function is this specialization constant (NVN_ALPHA_FUNC_*: 1 never, 2 less, 3 equal,
// 4 lequal, 5 greater, 6 notequal, 7 gequal, 8 always), so a pipeline without the test (8, the default) has none of it; the reference is a float push constant, so a reference that
// changes every draw (a dissolve) keeps one pipeline. Comparisons are ordered, but for notequal (a NaN alpha passes it), as on Metal
#define DMSH_VK_SPEC_ALPHA_FUNC 1        // uint, default 8 (always)
#define DMSH_VK_PUSH_ALPHA_REF 0         // the reference's byte offset in the pixel stage's push constant block
#define DMSH_VK_PUSH_SIZE 4              // the bytes of that block (the only push constants of the Vulkan output)

// Descriptor sets. Every module puts all its resources in the set of its stage, at dense bindings 0..n-1 in the translator's order; the reflection gives each binding's set and
// binding and the word offsets of both literals in the module ("patch"), so a replay may move them (fewer sets than maxBoundDescriptorSets allows, a stage left out) by writing two words
#define DMSH_VK_SET_VS 0
#define DMSH_VK_SET_PS 1
#define DMSH_VK_SET_HS 2
#define DMSH_VK_SET_DS 3
#define DMSH_VK_SET_GS 4
#define DMSH_VK_SET_CS 0
