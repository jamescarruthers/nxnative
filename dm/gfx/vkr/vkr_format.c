// NVNformat → Vulkan: one row per NVN format (nvn.h, 0x01–0xA2), with the texture / render-target format, an alternative when the device lacks it, the vertex attribute format,
// the component mapping and whether the stored bytes need a conversion on upload. Formats a device lacks are found at init (vkGetPhysicalDeviceFormatProperties); a texture of a
// format with no usable entry is refused with one red line per format (vkr_fmt_tex).
// Vulkan names packed formats from the most significant bit (R5G6B5: R in bits 11-15), Metal from the least (B5G6R5Unorm: B in bits 0-4); the bit layouts of NVN's packed formats are
// the ones dm/gfx/tex/nvn_fmt_mtl.c found (RGBA4: R, G, B, A from bit 0 up; the RGB 16-bit family: R from bit 0 up; the BGR family by its name, not verified with real data).
#include "vkr.h"
#include <string.h>

enum { I_ = VK_COMPONENT_SWIZZLE_IDENTITY, Z_ = VK_COMPONENT_SWIZZLE_ZERO, O_ = VK_COMPONENT_SWIZZLE_ONE, R_ = VK_COMPONENT_SWIZZLE_R, G_ = VK_COMPONENT_SWIZZLE_G,
       B_ = VK_COMPONENT_SWIZZLE_B, A_ = VK_COMPONENT_SWIZZLE_A };
#define ID {I_, I_, I_, I_}
#define X1 {I_, I_, I_, O_}        // no alpha: a reads as 1
#define VF_(x) VK_FORMAT_##x
#define VF(x) VF_(x)   // through a second macro, so that U is expanded before the paste
#define F(n, nm, tex, alt, vtx, kind, vkind, swz, up, note) [n] = {n, nm, VF(tex), VF(alt), VF(vtx), VKR_FMT_##kind, VKR_FMT_##vkind, swz, up, note}
#define U UNDEFINED
static const vkr_format T[0xA3] = {
    F(0x01, "R8", R8_UNORM, U, R8_UNORM, EXACT, EXACT, ID, 0, NULL),
    F(0x02, "R8SN", R8_SNORM, U, R8_SNORM, EXACT, EXACT, ID, 0, NULL),
    F(0x03, "R8UI", R8_UINT, U, R8_UINT, EXACT, EXACT, ID, 0, NULL),
    F(0x04, "R8I", R8_SINT, U, R8_SINT, EXACT, EXACT, ID, 0, NULL),
    F(0x05, "R16F", R16_SFLOAT, U, R16_SFLOAT, EXACT, EXACT, ID, 0, NULL),
    F(0x06, "R16", R16_UNORM, U, R16_UNORM, EXACT, EXACT, ID, 0, NULL),
    F(0x07, "R16SN", R16_SNORM, U, R16_SNORM, EXACT, EXACT, ID, 0, NULL),
    F(0x08, "R16UI", R16_UINT, U, R16_UINT, EXACT, EXACT, ID, 0, NULL),
    F(0x09, "R16I", R16_SINT, U, R16_SINT, EXACT, EXACT, ID, 0, NULL),
    F(0x0A, "R32F", R32_SFLOAT, U, R32_SFLOAT, EXACT, EXACT, ID, 0, NULL),
    F(0x0B, "R32UI", R32_UINT, U, R32_UINT, EXACT, EXACT, ID, 0, NULL),
    F(0x0C, "R32I", R32_SINT, U, R32_SINT, EXACT, EXACT, ID, 0, NULL),
    F(0x0D, "RG8", R8G8_UNORM, U, R8G8_UNORM, EXACT, EXACT, ID, 0, NULL),
    F(0x0E, "RG8SN", R8G8_SNORM, U, R8G8_SNORM, EXACT, EXACT, ID, 0, NULL),
    F(0x0F, "RG8UI", R8G8_UINT, U, R8G8_UINT, EXACT, EXACT, ID, 0, NULL),
    F(0x10, "RG8I", R8G8_SINT, U, R8G8_SINT, EXACT, EXACT, ID, 0, NULL),
    F(0x11, "RG16F", R16G16_SFLOAT, U, R16G16_SFLOAT, EXACT, EXACT, ID, 0, NULL),
    F(0x12, "RG16", R16G16_UNORM, U, R16G16_UNORM, EXACT, EXACT, ID, 0, NULL),
    F(0x13, "RG16SN", R16G16_SNORM, U, R16G16_SNORM, EXACT, EXACT, ID, 0, NULL),
    F(0x14, "RG16UI", R16G16_UINT, U, R16G16_UINT, EXACT, EXACT, ID, 0, NULL),
    F(0x15, "RG16I", R16G16_SINT, U, R16G16_SINT, EXACT, EXACT, ID, 0, NULL),
    F(0x16, "RG32F", R32G32_SFLOAT, U, R32G32_SFLOAT, EXACT, EXACT, ID, 0, NULL),
    F(0x17, "RG32UI", R32G32_UINT, U, R32G32_UINT, EXACT, EXACT, ID, 0, NULL),
    F(0x18, "RG32I", R32G32_SINT, U, R32G32_SINT, EXACT, EXACT, ID, 0, NULL),
    // three components: textures as four (a = 1), the stored 3-byte texels expanded on upload (not written: red); vertex attributes take them as they are
    F(0x19, "RGB8", R8G8B8A8_UNORM, U, R8G8B8_UNORM, SUBST, EXACT, X1, 1, "expanded to four components on upload"),
    F(0x1A, "RGB8SN", R8G8B8A8_SNORM, U, R8G8B8_SNORM, SUBST, EXACT, X1, 1, "expanded to four components on upload"),
    F(0x1B, "RGB8UI", R8G8B8A8_UINT, U, R8G8B8_UINT, SUBST, EXACT, X1, 1, "expanded to four components on upload"),
    F(0x1C, "RGB8I", R8G8B8A8_SINT, U, R8G8B8_SINT, SUBST, EXACT, X1, 1, "expanded to four components on upload"),
    F(0x1D, "RGB16F", R16G16B16A16_SFLOAT, U, R16G16B16_SFLOAT, SUBST, EXACT, X1, 1, "expanded to four components on upload"),
    F(0x1E, "RGB16", R16G16B16A16_UNORM, U, R16G16B16_UNORM, SUBST, EXACT, X1, 1, "expanded to four components on upload"),
    F(0x1F, "RGB16SN", R16G16B16A16_SNORM, U, R16G16B16_SNORM, SUBST, EXACT, X1, 1, "expanded to four components on upload"),
    F(0x20, "RGB16UI", R16G16B16A16_UINT, U, R16G16B16_UINT, SUBST, EXACT, X1, 1, "expanded to four components on upload"),
    F(0x21, "RGB16I", R16G16B16A16_SINT, U, R16G16B16_SINT, SUBST, EXACT, X1, 1, "expanded to four components on upload"),
    F(0x22, "RGB32F", R32G32B32A32_SFLOAT, U, R32G32B32_SFLOAT, SUBST, EXACT, X1, 1, "expanded to four components on upload"),
    F(0x23, "RGB32UI", R32G32B32A32_UINT, U, R32G32B32_UINT, SUBST, EXACT, X1, 1, "expanded to four components on upload"),
    F(0x24, "RGB32I", R32G32B32A32_SINT, U, R32G32B32_SINT, SUBST, EXACT, X1, 1, "expanded to four components on upload"),
    F(0x25, "RGBA8", R8G8B8A8_UNORM, U, R8G8B8A8_UNORM, EXACT, EXACT, ID, 0, NULL),
    F(0x26, "RGBA8SN", R8G8B8A8_SNORM, U, R8G8B8A8_SNORM, EXACT, EXACT, ID, 0, NULL),
    F(0x27, "RGBA8UI", R8G8B8A8_UINT, U, R8G8B8A8_UINT, EXACT, EXACT, ID, 0, NULL),
    F(0x28, "RGBA8I", R8G8B8A8_SINT, U, R8G8B8A8_SINT, EXACT, EXACT, ID, 0, NULL),
    F(0x29, "RGBA16F", R16G16B16A16_SFLOAT, U, R16G16B16A16_SFLOAT, EXACT, EXACT, ID, 0, NULL),
    F(0x2A, "RGBA16", R16G16B16A16_UNORM, U, R16G16B16A16_UNORM, EXACT, EXACT, ID, 0, NULL),
    F(0x2B, "RGBA16SN", R16G16B16A16_SNORM, U, R16G16B16A16_SNORM, EXACT, EXACT, ID, 0, NULL),
    F(0x2C, "RGBA16UI", R16G16B16A16_UINT, U, R16G16B16A16_UINT, EXACT, EXACT, ID, 0, NULL),
    F(0x2D, "RGBA16I", R16G16B16A16_SINT, U, R16G16B16A16_SINT, EXACT, EXACT, ID, 0, NULL),
    F(0x2E, "RGBA32F", R32G32B32A32_SFLOAT, U, R32G32B32A32_SFLOAT, EXACT, EXACT, ID, 0, NULL),
    F(0x2F, "RGBA32UI", R32G32B32A32_UINT, U, R32G32B32A32_UINT, EXACT, EXACT, ID, 0, NULL),
    F(0x30, "RGBA32I", R32G32B32A32_SINT, U, R32G32B32A32_SINT, EXACT, EXACT, ID, 0, NULL),
    // depth and stencil: the alternatives are wider (a render target loses nothing; stored depth bytes would need a conversion on upload, which games rarely make)
    F(0x31, "STENCIL8", S8_UINT, D32_SFLOAT_S8_UINT, UNDEFINED, EXACT, NONE, ID, 0, NULL),
    F(0x32, "DEPTH16", D16_UNORM, U, UNDEFINED, EXACT, NONE, ID, 0, NULL),
    F(0x33, "DEPTH24", X8_D24_UNORM_PACK32, D32_SFLOAT, UNDEFINED, EXACT, NONE, ID, 0, "alternative D32_SFLOAT: CPU-written depth would need converting"),
    F(0x34, "DEPTH32F", D32_SFLOAT, U, UNDEFINED, EXACT, NONE, ID, 0, NULL),
    F(0x35, "DEPTH24_STENCIL8", D24_UNORM_S8_UINT, D32_SFLOAT_S8_UINT, UNDEFINED, EXACT, NONE, ID, 0, "alternative D32_SFLOAT_S8_UINT: CPU-written depth would need converting"),
    F(0x36, "DEPTH32F_STENCIL8", D32_SFLOAT_S8_UINT, U, UNDEFINED, EXACT, NONE, ID, 0, "NVN stores 8 bytes per texel; a stored image would need repacking"),
    F(0x37, "RGBX8_SRGB", R8G8B8A8_SRGB, U, UNDEFINED, EXACT, NONE, X1, 0, NULL),
    F(0x38, "RGBA8_SRGB", R8G8B8A8_SRGB, U, UNDEFINED, EXACT, NONE, ID, 0, NULL),
    // 16-bit packed: RGBA4 is R, G, B, A from bit 0 up = Vulkan A4B4G4R4 (core 1.3, optional); the alternative R4G4B4A4 holds them reversed
    F(0x39, "RGBA4", A4B4G4R4_UNORM_PACK16, R4G4B4A4_UNORM_PACK16, UNDEFINED, EXACT, NONE, ID, 0, "alternative R4G4B4A4 read through the mapping a, b, g, r (vkr_fmt_tex)"),
    F(0x3A, "RGB5", A1B5G5R5_UNORM_PACK16, A1R5G5B5_UNORM_PACK16, UNDEFINED, EXACT, NONE, X1, 0, "A1B5G5R5 is VK_KHR_maintenance5; the alternative A1R5G5B5 is read with r and b swapped"),
    F(0x3B, "RGB5A1", A1B5G5R5_UNORM_PACK16, A1R5G5B5_UNORM_PACK16, UNDEFINED, EXACT, NONE, ID, 0, "as RGB5"),
    F(0x3C, "RGB565", B5G6R5_UNORM_PACK16, R5G6B5_UNORM_PACK16, UNDEFINED, EXACT, NONE, ID, 0, "alternative read with r and b swapped"),
    F(0x3D, "RGB10A2", A2B10G10R10_UNORM_PACK32, U, A2B10G10R10_UNORM_PACK32, EXACT, EXACT, ID, 0, NULL),
    F(0x3E, "RGB10A2UI", A2B10G10R10_UINT_PACK32, U, A2B10G10R10_UINT_PACK32, EXACT, EXACT, ID, 0, NULL),
    F(0x3F, "R11G11B10F", B10G11R11_UFLOAT_PACK32, U, B10G11R11_UFLOAT_PACK32, EXACT, SUBST, ID, 0, NULL),
    F(0x40, "RGB9E5F", E5B9G9R9_UFLOAT_PACK32, U, UNDEFINED, EXACT, NONE, ID, 0, NULL),
    // DXT / RGTC / BPTC = BC1-7 (Adreno has no BC formats: BC1-5 and BC7 are then decoded on the CPU at upload, vkr_bc.c; BC6H is not)
    F(0x41, "RGB_DXT1", BC1_RGB_UNORM_BLOCK, U, UNDEFINED, EXACT, NONE, X1, 0, NULL),
    F(0x42, "RGBA_DXT1", BC1_RGBA_UNORM_BLOCK, U, UNDEFINED, EXACT, NONE, ID, 0, NULL),
    F(0x43, "RGBA_DXT3", BC2_UNORM_BLOCK, U, UNDEFINED, EXACT, NONE, ID, 0, NULL),
    F(0x44, "RGBA_DXT5", BC3_UNORM_BLOCK, U, UNDEFINED, EXACT, NONE, ID, 0, NULL),
    F(0x45, "RGB_DXT1_SRGB", BC1_RGB_SRGB_BLOCK, U, UNDEFINED, EXACT, NONE, X1, 0, NULL),
    F(0x46, "RGBA_DXT1_SRGB", BC1_RGBA_SRGB_BLOCK, U, UNDEFINED, EXACT, NONE, ID, 0, NULL),
    F(0x47, "RGBA_DXT3_SRGB", BC2_SRGB_BLOCK, U, UNDEFINED, EXACT, NONE, ID, 0, NULL),
    F(0x48, "RGBA_DXT5_SRGB", BC3_SRGB_BLOCK, U, UNDEFINED, EXACT, NONE, ID, 0, NULL),
    F(0x49, "RGTC1_UNORM", BC4_UNORM_BLOCK, U, UNDEFINED, EXACT, NONE, ID, 0, NULL),
    F(0x4A, "RGTC1_SNORM", BC4_SNORM_BLOCK, U, UNDEFINED, EXACT, NONE, ID, 0, NULL),
    F(0x4B, "RGTC2_UNORM", BC5_UNORM_BLOCK, U, UNDEFINED, EXACT, NONE, ID, 0, NULL),
    F(0x4C, "RGTC2_SNORM", BC5_SNORM_BLOCK, U, UNDEFINED, EXACT, NONE, ID, 0, NULL),
    F(0x4D, "BPTC_UNORM", BC7_UNORM_BLOCK, U, UNDEFINED, EXACT, NONE, ID, 0, NULL),
    F(0x4E, "BPTC_UNORM_SRGB", BC7_SRGB_BLOCK, U, UNDEFINED, EXACT, NONE, ID, 0, NULL),
    F(0x4F, "BPTC_SFLOAT", BC6H_SFLOAT_BLOCK, U, UNDEFINED, EXACT, NONE, ID, 0, NULL),
    F(0x50, "BPTC_UFLOAT", BC6H_UFLOAT_BLOCK, U, UNDEFINED, EXACT, NONE, ID, 0, NULL),
    // integer storage read as float without normalizing: vertex attributes as SCALED (exact); textures as the integer format (the shader would have to convert: red when sampled)
    F(0x51, "R8_UI2F", R8_UINT, U, R8_USCALED, SUBST, EXACT, ID, 0, "texture read as integer"),
    F(0x52, "R8_I2F", R8_SINT, U, R8_SSCALED, SUBST, EXACT, ID, 0, "texture read as integer"),
    F(0x53, "R16_UI2F", R16_UINT, U, R16_USCALED, SUBST, EXACT, ID, 0, "texture read as integer"),
    F(0x54, "R16_I2F", R16_SINT, U, R16_SSCALED, SUBST, EXACT, ID, 0, "texture read as integer"),
    F(0x55, "R32_UI2F", R32_UINT, U, UNDEFINED, SUBST, NONE, ID, 0, "no 32-bit SCALED vertex format: a shader conversion is needed"),
    F(0x56, "R32_I2F", R32_SINT, U, UNDEFINED, SUBST, NONE, ID, 0, "as R32_UI2F"),
    F(0x57, "RG8_UI2F", R8G8_UINT, U, R8G8_USCALED, SUBST, EXACT, ID, 0, "texture read as integer"),
    F(0x58, "RG8_I2F", R8G8_SINT, U, R8G8_SSCALED, SUBST, EXACT, ID, 0, "texture read as integer"),
    F(0x59, "RG16_UI2F", R16G16_UINT, U, R16G16_USCALED, SUBST, EXACT, ID, 0, "texture read as integer"),
    F(0x5A, "RG16_I2F", R16G16_SINT, U, R16G16_SSCALED, SUBST, EXACT, ID, 0, "texture read as integer"),
    F(0x5B, "RG32_UI2F", R32G32_UINT, U, UNDEFINED, SUBST, NONE, ID, 0, "as R32_UI2F"),
    F(0x5C, "RG32_I2F", R32G32_SINT, U, UNDEFINED, SUBST, NONE, ID, 0, "as R32_UI2F"),
    F(0x5D, "RGB8_UI2F", UNDEFINED, U, R8G8B8_USCALED, NONE, EXACT, ID, 0, NULL),
    F(0x5E, "RGB8_I2F", UNDEFINED, U, R8G8B8_SSCALED, NONE, EXACT, ID, 0, NULL),
    F(0x5F, "RGB16_UI2F", UNDEFINED, U, R16G16B16_USCALED, NONE, EXACT, ID, 0, NULL),
    F(0x60, "RGB16_I2F", UNDEFINED, U, R16G16B16_SSCALED, NONE, EXACT, ID, 0, NULL),
    F(0x61, "RGB32_UI2F", UNDEFINED, U, UNDEFINED, NONE, NONE, ID, 0, NULL),
    F(0x62, "RGB32_I2F", UNDEFINED, U, UNDEFINED, NONE, NONE, ID, 0, NULL),
    F(0x63, "RGBA8_UI2F", R8G8B8A8_UINT, U, R8G8B8A8_USCALED, SUBST, EXACT, ID, 0, "texture read as integer"),
    F(0x64, "RGBA8_I2F", R8G8B8A8_SINT, U, R8G8B8A8_SSCALED, SUBST, EXACT, ID, 0, "texture read as integer"),
    F(0x65, "RGBA16_UI2F", R16G16B16A16_UINT, U, R16G16B16A16_USCALED, SUBST, EXACT, ID, 0, "texture read as integer"),
    F(0x66, "RGBA16_I2F", R16G16B16A16_SINT, U, R16G16B16A16_SSCALED, SUBST, EXACT, ID, 0, "texture read as integer"),
    F(0x67, "RGBA32_UI2F", R32G32B32A32_UINT, U, UNDEFINED, SUBST, NONE, ID, 0, "as R32_UI2F"),
    F(0x68, "RGBA32_I2F", R32G32B32A32_SINT, U, UNDEFINED, SUBST, NONE, ID, 0, "as R32_UI2F"),
    F(0x69, "RGB10A2SN", A2B10G10R10_SNORM_PACK32, U, A2B10G10R10_SNORM_PACK32, EXACT, EXACT, ID, 0, "optional in Vulkan: found at init"),
    F(0x6A, "RGB10A2I", A2B10G10R10_SINT_PACK32, U, A2B10G10R10_SINT_PACK32, EXACT, EXACT, ID, 0, "optional in Vulkan: found at init"),
    F(0x6B, "RGB10A2_UI2F", A2B10G10R10_UINT_PACK32, U, A2B10G10R10_USCALED_PACK32, SUBST, EXACT, ID, 0, "texture read as integer"),
    F(0x6C, "RGB10A2_I2F", A2B10G10R10_SINT_PACK32, U, A2B10G10R10_SSCALED_PACK32, SUBST, EXACT, ID, 0, "texture read as integer"),
    F(0x6D, "RGBX8", R8G8B8A8_UNORM, U, UNDEFINED, EXACT, NONE, X1, 0, NULL),
    F(0x6E, "RGBX8SN", R8G8B8A8_SNORM, U, UNDEFINED, EXACT, NONE, X1, 0, NULL),
    F(0x6F, "RGBX8UI", R8G8B8A8_UINT, U, UNDEFINED, EXACT, NONE, X1, 0, NULL),
    F(0x70, "RGBX8I", R8G8B8A8_SINT, U, UNDEFINED, EXACT, NONE, X1, 0, NULL),
    F(0x71, "RGBX16F", R16G16B16A16_SFLOAT, U, UNDEFINED, EXACT, NONE, X1, 0, NULL),
    F(0x72, "RGBX16", R16G16B16A16_UNORM, U, UNDEFINED, EXACT, NONE, X1, 0, NULL),
    F(0x73, "RGBX16SN", R16G16B16A16_SNORM, U, UNDEFINED, EXACT, NONE, X1, 0, NULL),
    F(0x74, "RGBX16UI", R16G16B16A16_UINT, U, UNDEFINED, EXACT, NONE, X1, 0, NULL),
    F(0x75, "RGBX16I", R16G16B16A16_SINT, U, UNDEFINED, EXACT, NONE, X1, 0, NULL),
    F(0x76, "RGBX32F", R32G32B32A32_SFLOAT, U, UNDEFINED, EXACT, NONE, X1, 0, NULL),
    F(0x77, "RGBX32UI", R32G32B32A32_UINT, U, UNDEFINED, EXACT, NONE, X1, 0, NULL),
    F(0x78, "RGBX32I", R32G32B32A32_SINT, U, UNDEFINED, EXACT, NONE, X1, 0, NULL),
    // 0x79-0x94 ASTC: filled by vkr_fmt_init (NVN's order of block sizes is Vulkan's: unorm 157 + 2k, sRGB 158 + 2k)
    F(0x95, "BGR565", R5G6B5_UNORM_PACK16, U, UNDEFINED, EXACT, NONE, ID, 0, "bit order by name, not verified"),
    F(0x96, "BGR5", A1R5G5B5_UNORM_PACK16, U, UNDEFINED, EXACT, NONE, X1, 0, "bit order by name, not verified"),
    F(0x97, "BGR5A1", A1R5G5B5_UNORM_PACK16, U, UNDEFINED, EXACT, NONE, ID, 0, "bit order by name, not verified"),
    F(0x98, "A1BGR5", R5G5B5A1_UNORM_PACK16, U, UNDEFINED, EXACT, NONE, ID, 0, "bit order by name, not verified"),
    F(0x99, "BGRX8", B8G8R8A8_UNORM, U, UNDEFINED, EXACT, NONE, X1, 0, NULL),
    F(0x9A, "BGRA8", B8G8R8A8_UNORM, U, B8G8R8A8_UNORM, EXACT, EXACT, ID, 0, NULL),
    F(0x9B, "BGRX8_SRGB", B8G8R8A8_SRGB, U, UNDEFINED, EXACT, NONE, X1, 0, NULL),
    F(0x9C, "BGRA8_SRGB", B8G8R8A8_SRGB, U, UNDEFINED, EXACT, NONE, ID, 0, NULL),
    F(0xA2, "R64UI", R64_UINT, R32G32_UINT, UNDEFINED, EXACT, NONE, ID, 0, "R64_UINT is optional; the alternative serves copies, not 64-bit atomics"),
};
#undef F
static vkr_format g_astc[28];
static const char *k_astc_names[28] = {
    "RGBA_ASTC_4x4", "RGBA_ASTC_5x4", "RGBA_ASTC_5x5", "RGBA_ASTC_6x5", "RGBA_ASTC_6x6", "RGBA_ASTC_8x5", "RGBA_ASTC_8x6", "RGBA_ASTC_8x8", "RGBA_ASTC_10x5",
    "RGBA_ASTC_10x6", "RGBA_ASTC_10x8", "RGBA_ASTC_10x10", "RGBA_ASTC_12x10", "RGBA_ASTC_12x12",
    "RGBA_ASTC_4x4_SRGB", "RGBA_ASTC_5x4_SRGB", "RGBA_ASTC_5x5_SRGB", "RGBA_ASTC_6x5_SRGB", "RGBA_ASTC_6x6_SRGB", "RGBA_ASTC_8x5_SRGB", "RGBA_ASTC_8x6_SRGB",
    "RGBA_ASTC_8x8_SRGB", "RGBA_ASTC_10x5_SRGB", "RGBA_ASTC_10x6_SRGB", "RGBA_ASTC_10x8_SRGB", "RGBA_ASTC_10x10_SRGB", "RGBA_ASTC_12x10_SRGB", "RGBA_ASTC_12x12_SRGB",
};
static void astc_rows(void) {
    for (int i = 0; i < 28; i++) {
        int k = i % 14, srgb = i >= 14;
        g_astc[i] = (vkr_format){0x79 + i, k_astc_names[i], (VkFormat)(VK_FORMAT_ASTC_4x4_UNORM_BLOCK + 2 * k + srgb), VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED,
                                 VKR_FMT_EXACT, VKR_FMT_NONE, ID, 0, "decompressing on upload for a device without ASTC is not written"};
    }
}

const vkr_format *vkr_fmt(int f) {
    if (f >= 0x79 && f <= 0x94) { if (!g_astc[0].nvn) astc_rows(); return &g_astc[f - 0x79]; }
    if (f <= 0 || f >= (int)(sizeof T / sizeof *T) || !T[f].nvn) return NULL;
    return &T[f];
}

static VkFormatProperties g_props[0xA3][2];   // [nvn format][0 tex, 1 alt]
void vkr_fmt_init(void) {
    astc_rows();
    for (int f = 1; f < 0xA3; f++) {
        const vkr_format *e = vkr_fmt(f);
        if (!e) continue;
        // A1B5G5R5 is VK_KHR_maintenance5's, which the device is not asked for: a format of an extension not enabled is not a valid query (the validation layer says so),
        // so it counts as absent and the alternative is used
        if (e->tex && e->tex != VK_FORMAT_A1B5G5R5_UNORM_PACK16_KHR) vkGetPhysicalDeviceFormatProperties(g_vk.phys, e->tex, &g_props[f][0]);
        if (e->alt) vkGetPhysicalDeviceFormatProperties(g_vk.phys, e->alt, &g_props[f][1]);
    }
}
VkFormat vkr_fmt_tex(int f, VkFormatFeatureFlags need) {
    const vkr_format *e = vkr_fmt(f);
    if (g_vk.bc_off && f >= 0x41 && f <= 0x50) {   // no BC on the device (or DM_VK_BC=cpu): decoded on the CPU into an uncompressed format (vkr_bc.c)
        VkFormat t = vkr_bc_target(f);
        if (!t) VKR_LOG("[RED] [vk] NVN format %#x (%s): BC6H is not decoded on the CPU and the device has no BC: not drawn", f, e ? e->name : "?");
        return t;
    }
    if (!e || !e->tex) {
        VKR_LOG("[RED] [vk] NVN format %#x (%s) has no Vulkan texture format", f, e ? e->name : "unknown");
        return VK_FORMAT_UNDEFINED;
    }
    if ((g_props[f][0].optimalTilingFeatures & need) == need) return e->tex;
    if (e->alt && (g_props[f][1].optimalTilingFeatures & need) == need) return e->alt;
    VKR_LOG("[RED] [vk] NVN format %#x (%s): the device does not offer %#x for %s%s", f, e->name, need, e->name, e->alt ? " nor its alternative" : "");
    return VK_FORMAT_UNDEFINED;
}
// The component mapping of a texture of NVN format f made in Vulkan format vf: the row's own, and the alternatives' swaps
VkComponentMapping vkr_fmt_mapping(int f, VkFormat vf) {
    const vkr_format *e = vkr_fmt(f);
    VkComponentMapping m = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
    if (!e) return m;
    m.r = e->swz[0]; m.g = e->swz[1]; m.b = e->swz[2]; m.a = e->swz[3];
    if (vf == e->alt && vf != e->tex) {
        if (vf == VK_FORMAT_R4G4B4A4_UNORM_PACK16) { m.r = VK_COMPONENT_SWIZZLE_A; m.g = VK_COMPONENT_SWIZZLE_B; m.b = VK_COMPONENT_SWIZZLE_G; m.a = VK_COMPONENT_SWIZZLE_R; }
        else if (vf == VK_FORMAT_A1R5G5B5_UNORM_PACK16 || vf == VK_FORMAT_R5G6B5_UNORM_PACK16) { m.r = VK_COMPONENT_SWIZZLE_B; m.b = VK_COMPONENT_SWIZZLE_R; }
    }
    return m;
}
int vkr_fmt_is_depth(VkFormat f) {
    return f == VK_FORMAT_D16_UNORM || f == VK_FORMAT_X8_D24_UNORM_PACK32 || f == VK_FORMAT_D32_SFLOAT || f == VK_FORMAT_D24_UNORM_S8_UINT ||
           f == VK_FORMAT_D32_SFLOAT_S8_UINT || f == VK_FORMAT_D16_UNORM_S8_UINT || f == VK_FORMAT_S8_UINT;
}
int vkr_fmt_has_stencil(VkFormat f) { return f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT || f == VK_FORMAT_D16_UNORM_S8_UINT || f == VK_FORMAT_S8_UINT; }
int vkr_fmt_has_depth(VkFormat f) { return vkr_fmt_is_depth(f) && f != VK_FORMAT_S8_UINT; }
