// BC1-5 and BC7 decoded on the CPU, for a device without textureCompressionBC (Adreno has none; dm/gfx/tex has no decoder of its own: the Metal replay requires BC on the GPU).
// A texture of a BC format is then made in the uncompressed format vkr_bc_target names and its blocks are decoded at upload (vkr_tex.c upload). DM_VK_BC=cpu forces the path on a
// device that has BC (vkr_device.c). BC6H (half floats) is not decoded: such textures are refused with a red line. The decoders follow the formats' specifications (the Khronos
// Data Format Specification, "BC1", ..., "BPTC"); the tests hold them against the device's own decoding of the same blocks (t_vk_nvn.c, part 10).
#include "vkr.h"
#include <string.h>

VkFormat vkr_bc_target(int f) {
    switch (f) {
        case 0x41: case 0x42: case 0x43: case 0x44: case 0x4D: return VK_FORMAT_R8G8B8A8_UNORM;      // DXT1 RGB / RGBA, DXT3, DXT5, BPTC
        case 0x45: case 0x46: case 0x47: case 0x48: case 0x4E: return VK_FORMAT_R8G8B8A8_SRGB;       // their sRGB forms
        case 0x49: return VK_FORMAT_R8_UNORM;
        case 0x4A: return VK_FORMAT_R8_SNORM;
        case 0x4B: return VK_FORMAT_R8G8_UNORM;
        case 0x4C: return VK_FORMAT_R8G8_SNORM;
        default: return VK_FORMAT_UNDEFINED;
    }
}

// ---------- BC1-5 ----------
static void rgb565(uint16_t c, uint8_t o[3]) {
    unsigned r = c >> 11, g = c >> 5 & 63, b = c & 31;
    o[0] = (uint8_t)(r << 3 | r >> 2); o[1] = (uint8_t)(g << 2 | g >> 4); o[2] = (uint8_t)(b << 3 | b >> 2);
}
// a BC1 colour block; four: the four-colour form whatever the endpoints' order (BC2 and BC3 colour blocks)
static void bc1(const uint8_t *b, uint8_t out[64], int four) {
    uint16_t c0 = (uint16_t)(b[0] | b[1] << 8), c1 = (uint16_t)(b[2] | b[3] << 8);
    uint8_t p[4][4]; rgb565(c0, p[0]); rgb565(c1, p[1]); p[0][3] = p[1][3] = p[2][3] = 255; p[3][3] = 255;
    for (int k = 0; k < 3; k++) {
        if (four || c0 > c1) { p[2][k] = (uint8_t)((2 * p[0][k] + p[1][k]) / 3); p[3][k] = (uint8_t)((p[0][k] + 2 * p[1][k]) / 3); }
        else { p[2][k] = (uint8_t)((p[0][k] + p[1][k]) / 2); p[3][k] = 0; }
    }
    if (!four && c0 <= c1) p[3][3] = 0;   // the transparent black of the three-colour form
    uint32_t ix = (uint32_t)b[4] | (uint32_t)b[5] << 8 | (uint32_t)b[6] << 16 | (uint32_t)b[7] << 24;
    for (int i = 0; i < 16; i++) memcpy(out + 4 * i, p[ix >> (2 * i) & 3], 4);
}
// a BC4 channel block: 16 values, unsigned (0-255) or signed (-127-127, as SNORM bytes)
static void bc4(const uint8_t *b, uint8_t *out, int stride, int sgn) {
    int r0 = sgn ? (int8_t)b[0] : b[0], r1 = sgn ? (int8_t)b[1] : b[1];
    if (sgn) { if (r0 < -127) r0 = -127; if (r1 < -127) r1 = -127; }
    int v[8] = {r0, r1};
    if (r0 > r1) for (int i = 1; i < 7; i++) v[i + 1] = ((7 - i) * r0 + i * r1) / 7;
    else { for (int i = 1; i < 5; i++) v[i + 1] = ((5 - i) * r0 + i * r1) / 5; v[6] = sgn ? -127 : 0; v[7] = sgn ? 127 : 255; }
    uint64_t ix = 0; for (int i = 0; i < 6; i++) ix |= (uint64_t)b[2 + i] << (8 * i);
    for (int i = 0; i < 16; i++) out[i * stride] = (uint8_t)v[ix >> (3 * i) & 7];
}

// ---------- BC7 ----------
// The partitions of two and three subsets (texel i's subset: bit i, or bits 2i and 2i + 1) and the anchor texels of the second and third subsets
static const uint16_t P2[64] = {
    0xCCCC, 0x8888, 0xEEEE, 0xECC8, 0xC880, 0xFEEC, 0xFEC8, 0xEC80, 0xC800, 0xFFEC, 0xFE80, 0xE800, 0xFFE8, 0xFF00, 0xFFF0, 0xF000,
    0xF710, 0x008E, 0x7100, 0x08CE, 0x008C, 0x7310, 0x3100, 0x8CCE, 0x088C, 0x3110, 0x6666, 0x366C, 0x17E8, 0x0FF0, 0x718E, 0x399C,
    0xAAAA, 0xF0F0, 0x5A5A, 0x33CC, 0x3C3C, 0x55AA, 0x9696, 0xA55A, 0x73CE, 0x13C8, 0x324C, 0x3BDC, 0x6996, 0xC33C, 0x9966, 0x0660,
    0x0272, 0x04E4, 0x4E40, 0x2720, 0xC936, 0x936C, 0x39C6, 0x639C, 0x9336, 0x9CC6, 0x817E, 0xE718, 0xCCF0, 0x0FCC, 0x7744, 0xEE22};
static const uint32_t P3[64] = {
    0xAA685050, 0x6A5A5040, 0x5A5A4200, 0x5450A0A8, 0xA5A50000, 0xA0A05050, 0x5555A0A0, 0x5A5A5050, 0xAA550000, 0xAA555500, 0xAAAA5500, 0x90909090, 0x94949494, 0xA4A4A4A4, 0xA9A59450, 0x2A0A4250,
    0xA5945040, 0x0A425054, 0xA5A5A500, 0x55A0A0A0, 0xA8A85454, 0x6A6A4040, 0xA4A45000, 0x1A1A0500, 0x0050A4A4, 0xAAA59090, 0x14696914, 0x69691400, 0xA08585A0, 0xAA821414, 0x50A4A450, 0x6A5A0200,
    0xA9A58000, 0x5090A0A8, 0xA8A09050, 0x24242424, 0x00AA5500, 0x24924924, 0x24499224, 0x50A50A50, 0x500AA550, 0xAAAA4444, 0x66660000, 0xA5A0A5A0, 0x50A050A0, 0x69286928, 0x44AAAA44, 0x66666600,
    0xAA444444, 0x54A854A8, 0x95809580, 0x96969600, 0xA85454A8, 0x80959580, 0xAA141414, 0x96960000, 0xAAAA1414, 0xA05050A0, 0xA0A5A5A0, 0x96000000, 0x40804080, 0xA9A8A9A8, 0xAAAAAA44, 0x2A4A5254};
static const uint8_t A2[64] = {15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 2, 8, 2, 2, 8, 8, 15, 2, 8, 2, 2, 8, 8, 2, 2,
                               15, 15, 6, 8, 2, 8, 15, 15, 2, 8, 2, 2, 2, 15, 15, 6, 6, 2, 6, 8, 15, 15, 2, 2, 15, 15, 15, 15, 15, 2, 2, 15};
static const uint8_t A3a[64] = {3, 3, 15, 15, 8, 3, 15, 15, 8, 8, 6, 6, 6, 5, 3, 3, 3, 3, 8, 15, 3, 3, 6, 10, 5, 8, 8, 6, 8, 5, 15, 15,
                                8, 15, 3, 5, 6, 10, 8, 15, 15, 3, 15, 5, 15, 15, 15, 15, 3, 15, 5, 5, 5, 8, 5, 10, 5, 10, 8, 13, 15, 12, 3, 3};
static const uint8_t A3b[64] = {15, 8, 8, 3, 15, 15, 3, 8, 15, 15, 15, 15, 15, 15, 15, 8, 15, 8, 15, 3, 15, 8, 15, 8, 3, 15, 6, 10, 15, 15, 10, 8,
                                15, 3, 15, 10, 10, 8, 9, 10, 6, 15, 8, 15, 3, 6, 6, 8, 15, 3, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 3, 15, 15, 8};
static const uint8_t W2[4] = {0, 21, 43, 64}, W3[8] = {0, 9, 18, 27, 37, 46, 55, 64}, W4[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};
typedef struct { const uint8_t *b; unsigned at; } bits;
static unsigned rd(bits *r, unsigned n) {
    unsigned v = 0;
    for (unsigned i = 0; i < n; i++, r->at++) v |= (unsigned)(r->b[r->at >> 3] >> (r->at & 7) & 1) << i;
    return v;
}
static const uint8_t *weights(unsigned n) { return n == 2 ? W2 : n == 3 ? W3 : W4; }
static void bc7(const uint8_t *blk, uint8_t out[64]) {
    static const uint8_t NS[8] = {3, 2, 3, 2, 1, 1, 1, 2}, PB[8] = {4, 6, 6, 6, 0, 0, 0, 6}, RB[8] = {0, 0, 0, 0, 2, 2, 0, 0}, ISB[8] = {0, 0, 0, 0, 1, 0, 0, 0},
                         CB[8] = {4, 6, 5, 7, 5, 7, 7, 5}, AB[8] = {0, 0, 0, 0, 6, 8, 7, 5}, EPB[8] = {1, 0, 0, 1, 0, 0, 1, 1}, SPB[8] = {0, 1, 0, 0, 0, 0, 0, 0},
                         IB[8] = {3, 3, 2, 2, 2, 2, 4, 2}, IB2[8] = {0, 0, 0, 0, 3, 2, 0, 0};
    bits r = {blk, 0};
    unsigned m = 0; while (m < 8 && !rd(&r, 1)) m++;
    if (m == 8) { memset(out, 0, 64); return; }   // a reserved mode: transparent black
    unsigned ns = NS[m], part = rd(&r, PB[m]), rot = rd(&r, RB[m]), isel = rd(&r, ISB[m]);
    unsigned ep[6][4], pb[6] = {0};
    for (unsigned c = 0; c < 3; c++) for (unsigned i = 0; i < 2 * ns; i++) ep[i][c] = rd(&r, CB[m]);
    for (unsigned i = 0; i < 2 * ns; i++) ep[i][3] = AB[m] ? rd(&r, AB[m]) : 255;
    if (EPB[m]) for (unsigned i = 0; i < 2 * ns; i++) pb[i] = rd(&r, 1);
    if (SPB[m]) for (unsigned s = 0; s < ns; s++) pb[2 * s] = pb[2 * s + 1] = rd(&r, 1);
    int hasp = EPB[m] || SPB[m];
    for (unsigned i = 0; i < 2 * ns; i++) for (unsigned c = 0; c < 4; c++) {
        unsigned n = c < 3 ? CB[m] : AB[m];
        if (!n) continue;
        unsigned v = ep[i][c];
        if (hasp) { v = v << 1 | pb[i]; n++; }
        v <<= 8 - n; ep[i][c] = v | v >> n;
    }
    unsigned sub[16];
    for (unsigned i = 0; i < 16; i++) sub[i] = ns == 1 ? 0 : ns == 2 ? (P2[part] >> i & 1) : (P3[part] >> (2 * i) & 3);
    unsigned anchor[3] = {0, ns == 2 ? A2[part] : A3a[part], A3b[part]};
    unsigned ix[16], ix2[16] = {0};
    for (unsigned i = 0; i < 16; i++) {
        int is_anchor = i == 0 || (ns > 1 && i == anchor[1]) || (ns > 2 && i == anchor[2]);
        ix[i] = rd(&r, IB[m] - (is_anchor ? 1 : 0));
    }
    if (IB2[m]) for (unsigned i = 0; i < 16; i++) ix2[i] = rd(&r, IB2[m] - (i == 0 ? 1 : 0));
    for (unsigned i = 0; i < 16; i++) {
        const unsigned *e0 = ep[2 * sub[i]], *e1 = ep[2 * sub[i] + 1];
        unsigned ci = ix[i], cbits = IB[m], ai = ix[i], abits = IB[m];
        if (IB2[m]) { if (isel) { ci = ix2[i]; cbits = IB2[m]; } else { ai = ix2[i]; abits = IB2[m]; } }
        uint8_t px[4];
        for (unsigned c = 0; c < 4; c++) {
            unsigned w = c < 3 ? weights(cbits)[ci] : weights(abits)[ai];
            px[c] = (uint8_t)(((64 - w) * e0[c] + w * e1[c] + 32) >> 6);
        }
        if (rot) { uint8_t t = px[3]; px[3] = px[rot - 1]; px[rot - 1] = t; }
        memcpy(out + 4 * i, px, 4);
    }
}

int vkr_bc_decode(int f, const uint8_t *b, uint8_t out[64]) {
    switch (f) {
        case 0x41: case 0x45: bc1(b, out, 0); for (int i = 0; i < 16; i++) out[4 * i + 3] = 255; return 1;   // RGB: no alpha, its three-colour black is opaque
        case 0x42: case 0x46: bc1(b, out, 0); return 1;
        case 0x43: case 0x47:   // DXT3: explicit 4-bit alpha, then a colour block
            bc1(b + 8, out, 1);
            for (int i = 0; i < 16; i++) { unsigned a = b[i / 2] >> (4 * (i & 1)) & 15; out[4 * i + 3] = (uint8_t)(a << 4 | a); }
            return 1;
        case 0x44: case 0x48: bc1(b + 8, out, 1); bc4(b, out + 3, 4, 0); return 1;   // DXT5: a BC4 alpha block, then a colour block
        case 0x49: case 0x4A: bc4(b, out, 1, f == 0x4A); return 1;                    // RGTC1: one channel (R8)
        case 0x4B: case 0x4C: bc4(b, out, 2, f == 0x4C); bc4(b + 8, out + 1, 2, f == 0x4C); return 1;   // RGTC2: two (RG8)
        case 0x4D: case 0x4E: bc7(b, out); return 1;
        default: return 0;
    }
}
