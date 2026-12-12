// Linux / Android compat (dm/host/linux): the album's PNG encoder (hle_album.c's album_write_png; on Apple it is CoreGraphics + ImageIO). It writes what ImageIO writes
// for the same CGImage: 8-bit RGB (the RGBA buffer's alpha byte is skipped, kCGImageAlphaNoneSkipLast), sRGB (an sRGB chunk, rendering intent perceptual, as the image's
// kCGColorSpaceSRGB), not interlaced. Compression is zlib's deflate (the system's libz on glibc and in the NDK), each row filtered with Sub, which costs little and keeps
// screenshots near ImageIO's size. Returns 1 on success; 0 with errno set (the caller turns ENOSPC / EDQUOT into the album's "storage full").
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

int dm_album_png_write(const char *path, const uint8_t *rgba, size_t w, size_t h);

static void be32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

static int chunk(FILE *f, const char *type, const uint8_t *data, uint32_t n) {
    uint8_t head[8];
    be32(head, n);
    memcpy(head + 4, type, 4);
    uLong crc = crc32(crc32(0, NULL, 0), head + 4, 4);
    if (n) crc = crc32(crc, data, n);
    uint8_t tail[4];
    be32(tail, (uint32_t)crc);
    return fwrite(head, 1, 8, f) == 8 && (!n || fwrite(data, 1, n, f) == n) && fwrite(tail, 1, 4, f) == 4;
}

int dm_album_png_write(const char *path, const uint8_t *rgba, size_t w, size_t h) {
    if (!path || !rgba || !w || !h || w > 0x7fffffffu || h > 0x7fffffffu || w > (SIZE_MAX - 1) / 3) { errno = EINVAL; return 0; }
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    size_t row_n = 1 + w * 3;
    uint8_t *row = malloc(row_n), *out = malloc(1u << 16);
    z_stream z;
    memset(&z, 0, sizeof z);
    int ok = row && out && deflateInit(&z, 6) == Z_OK;
    int z_open = ok;
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    uint8_t ihdr[13];
    be32(ihdr, (uint32_t)w); be32(ihdr + 4, (uint32_t)h);
    ihdr[8] = 8; ihdr[9] = 2; ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;   // 8 bits, RGB, deflate, adaptive filtering, no interlace
    static const uint8_t srgb[1] = {0};                                   // perceptual
    ok = ok && fwrite(sig, 1, 8, f) == 8 && chunk(f, "IHDR", ihdr, 13) && chunk(f, "sRGB", srgb, 1);
    for (size_t y = 0; ok && y <= h; y++) {
        int flush = y == h ? Z_FINISH : Z_NO_FLUSH;
        if (y < h) {
            const uint8_t *s = rgba + y * w * 4;
            row[0] = 1;   // Sub: each byte minus the same channel of the pixel to its left
            for (size_t x = 0; x < w; x++)
                for (int c = 0; c < 3; c++)
                    row[1 + x * 3 + c] = (uint8_t)(s[x * 4 + c] - (x ? s[(x - 1) * 4 + c] : 0));
            z.next_in = row; z.avail_in = (uInt)row_n;
        } else {
            z.next_in = NULL; z.avail_in = 0;
        }
        int r;
        do {
            z.next_out = out; z.avail_out = 1u << 16;
            r = deflate(&z, flush);
            if (r == Z_STREAM_ERROR) { ok = 0; errno = EIO; break; }
            uint32_t n = (1u << 16) - z.avail_out;
            if (n && !chunk(f, "IDAT", out, n)) { ok = 0; break; }
        } while (z.avail_out == 0 || (flush == Z_FINISH && r != Z_STREAM_END));
    }
    ok = ok && chunk(f, "IEND", NULL, 0);
    if (z_open) deflateEnd(&z);
    free(row); free(out);
    int err = ok ? 0 : (errno ? errno : EIO);
    if (fclose(f) != 0 && ok) { ok = 0; err = errno ? errno : EIO; }
    if (!ok) errno = err;
    return ok;
}
