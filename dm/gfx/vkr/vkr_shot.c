// Pictures written out (DM_NVN_SHOT, tests): PNG with stored (uncompressed) deflate blocks, so no zlib is needed, and binary PPM.
#include "vkr.h"
#include <stdlib.h>
#include <string.h>

static uint32_t crc_tab[256];
static void crc_init(void) {
    if (crc_tab[1]) return;
    for (uint32_t n = 0; n < 256; n++) { uint32_t c = n; for (int k = 0; k < 8; k++) c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1; crc_tab[n] = c; }
}
static uint32_t crc(uint32_t c, const uint8_t *p, size_t n) { c = ~c; while (n--) c = crc_tab[(c ^ *p++) & 0xff] ^ (c >> 8); return ~c; }
static void be32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static int chunk(FILE *f, const char *type, const uint8_t *data, uint32_t n) {
    uint8_t h[8]; be32(h, n); memcpy(h + 4, type, 4);
    uint32_t c = crc(0, h + 4, 4); c = crc(c, data, n);
    uint8_t t[4]; be32(t, c);
    return fwrite(h, 1, 8, f) == 8 && (!n || fwrite(data, 1, n, f) == n) && fwrite(t, 1, 4, f) == 4;
}
int vkr_write_png(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h, size_t row) {
    crc_init();
    size_t raw = (size_t)h * (1 + (size_t)w * 4), nblk = raw / 65535 + 1;
    size_t zn = 2 + raw + nblk * 5 + 4;
    uint8_t *z = malloc(zn), *line = malloc(raw);
    if (!z || !line) { free(z); free(line); return 0; }
    for (uint32_t y = 0; y < h; y++) { line[(size_t)y * (1 + w * 4)] = 0; memcpy(line + (size_t)y * (1 + w * 4) + 1, rgba + (size_t)y * row, (size_t)w * 4); }
    size_t o = 0; z[o++] = 0x78; z[o++] = 0x01;
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < raw; i++) { a = (a + line[i]) % 65521; b = (b + a) % 65521; }
    for (size_t at = 0; at < raw || at == 0; ) {
        size_t n = raw - at > 65535 ? 65535 : raw - at;
        z[o++] = at + n >= raw ? 1 : 0; z[o++] = (uint8_t)n; z[o++] = (uint8_t)(n >> 8); z[o++] = (uint8_t)~n; z[o++] = (uint8_t)(~n >> 8);
        memcpy(z + o, line + at, n); o += n; at += n;
        if (!raw) break;
    }
    be32(z + o, b << 16 | a); o += 4;
    FILE *f = fopen(path, "wb");
    int ok = f != NULL;
    if (f) {
        static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
        uint8_t ihdr[13]; be32(ihdr, w); be32(ihdr + 4, h); ihdr[8] = 8; ihdr[9] = 6; ihdr[10] = ihdr[11] = ihdr[12] = 0;
        ok = fwrite(sig, 1, 8, f) == 8 && chunk(f, "IHDR", ihdr, 13) && chunk(f, "IDAT", z, (uint32_t)o) && chunk(f, "IEND", NULL, 0);
        ok = (fclose(f) == 0) && ok;
    }
    free(z); free(line);
    return ok;
}
int vkr_write_ppm(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h, size_t row) {
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    fprintf(f, "P6\n%u %u\n255\n", w, h);
    int ok = 1;
    for (uint32_t y = 0; y < h && ok; y++) for (uint32_t x = 0; x < w && ok; x++) ok = fwrite(rgba + (size_t)y * row + (size_t)x * 4, 1, 3, f) == 3;
    return (fclose(f) == 0) && ok;
}
