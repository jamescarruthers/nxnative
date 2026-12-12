// Android (dm/host/linux): H.264 (AVC) decoding for the movie decoders (hle_movie.c, hle_codec_video.c), the hle_movie_avc.h interface on the NDK's AMediaCodec, in place of
// hle_movie_avc.c (VideoToolbox). Makefile.linux builds it for TARGET=android only; Linux (glibc) builds hle_movie_avc.c against the absent VideoToolbox, which decodes nothing
// ([RED], black pictures). Compile-checked with the NDK (API 29); never run here: it needs an Android device, and its hardware decoder's output formats are the open question.
// How it maps the interface:
//   - SPS / PPS: Configure's csd-0 / csd-1 (Annex B) or the MP4 avcC record (converted to Annex B) become MediaCodec's csd-0 (SPS) and csd-1 (PPS); a change re-creates
//     the codec at the next access unit. Without them the codec is made anyway and takes the parameter sets in the stream (in-band).
//   - mavc_decode queues one access unit (Annex B, as MediaCodec takes it) and collects every picture the codec has finished. MediaCodec hands pictures out in presentation
//     order, so no reorder queue is needed (hle_movie_avc.c rebuilds that order from the POC because VideoToolbox decodes in decode order). Each picture is copied out at once
//     into its own NV12 buffer (the codec's output buffer goes back immediately, so input never stalls behind pictures the game has not taken yet).
//   - Output layouts: COLOR_FormatYUV420SemiPlanar (21, NV12) and COLOR_FormatYUV420Planar (19, I420), with the stride, slice height and crop the output format gives.
//     Vendor tiled layouts (e.g. Qualcomm's 0x7FA30C04) are refused with a [RED] line and the pictures stay black.
//   - mavc_take(flush) sends end of stream and drains every picture; the next access unit flushes the codec and goes on. mavc_drop discards pictures and flushes the codec.
//   - Colour: the output format's color-standard (1 BT.709, 2 / 4 BT.601, 6 BT.2020); unknown: BT.709 from 720 lines up, as hle_movie_avc.c. RGBA mode converts with that
//     matrix (video range), as VideoToolbox's BGRA conversion does.
//   - The app's lifecycle wait (movie_vt_wait, hle_movie.c) is kept: no input is queued while the app is in the background, and a cancelled wait decodes nothing.
#include "../hle.h"
#include "../hle_movie_avc.h"
#include "../hle_movie_vt.h"
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <stdlib.h>
#include <string.h>

enum { AVC_QMAX = 32, COLOR_I420 = 19, COLOR_NV12 = 21 };
typedef struct { uint8_t *nv12; int w, h; int64_t pts; } avc_pic;
struct mavc {
    movie_vt_control *control;
    AMediaCodec *codec; int started, eos_sent, eos_done, dirty, rgba, red;
    uint8_t sps[512], pps[512]; size_t nsps, npps;
    int color, stride, slice, width, height, crop_l, crop_t, crop_r, crop_b, standard;
    avc_pic q[AVC_QMAX]; int nq;
    avc_pic held;   // mavc_take_picture's picture, valid until the next call
};
#define AVC_RED(a, ...) do { if (!(a)->red++) LOG("[RED] movie: H.264 (MediaCodec): " __VA_ARGS__); } while (0)

mavc *mavc_new(movie_vt_control *control) { mavc *a = calloc(1, sizeof *a); if (!a) die("movie: AVC decoder allocation failed"); a->control = control; return a; }
static void pics_free(mavc *a) { for (int i = 0; i < a->nq; i++) free(a->q[i].nv12); a->nq = 0; free(a->held.nv12); a->held.nv12 = NULL; }
static void codec_close(mavc *a) {
    if (a->codec) { if (a->started) AMediaCodec_stop(a->codec); AMediaCodec_delete(a->codec); }
    a->codec = NULL; a->started = a->eos_sent = a->eos_done = 0;
}
void mavc_free(mavc *a) { if (!a) return; codec_close(a); pics_free(a); free(a); }
void mavc_drop(mavc *a) {
    pics_free(a);
    if (a->started) { AMediaCodec_flush(a->codec); a->eos_sent = a->eos_done = 0; }
}
int mavc_queued(const mavc *a) { return a->nq; }
int mavc_ready(const mavc *a) { return a->nq > 0; }
void mavc_set_rgba(mavc *a) { a->rgba = 1; }
int mavc_bt709(const mavc *a, int h) { return a->standard == 1 ? 1 : a->standard == 2 || a->standard == 4 || a->standard == 6 ? 0 : h >= 720; }
static int matrix_of(const mavc *a, int h) { return a->standard == 6 ? 5 : mavc_bt709(a, h) ? 2 : 1; }

// Annex B NAL units: calls fn for each (without its start code)
static void nal_each(const uint8_t *p, size_t n, void (*fn)(mavc *, const uint8_t *, size_t), mavc *a) {
    size_t i = 0, s = (size_t)-1;
    while (i + 3 <= n) {
        if (!p[i] && !p[i + 1] && p[i + 2] == 1) { if (s != (size_t)-1) { size_t e = i; while (e > s && !p[e - 1]) e--; fn(a, p + s, e - s); } i += 3; s = i; continue; }
        i++;
    }
    if (s != (size_t)-1 && s < n) fn(a, p + s, n - s);
}
static void keep_param(mavc *a, const uint8_t *nal, size_t n) {
    int type = n ? nal[0] & 31 : 0;
    uint8_t *dst = type == 7 ? a->sps : type == 8 ? a->pps : NULL; size_t *dn = type == 7 ? &a->nsps : &a->npps;
    if (!dst || n + 4 > 512) return;
    static const uint8_t sc[4] = {0, 0, 0, 1};
    if (*dn == n + 4 && !memcmp(dst + 4, nal, n)) return;   // unchanged
    memcpy(dst, sc, 4); memcpy(dst + 4, nal, n); *dn = n + 4; a->dirty = 1;
}
void mavc_param_sets(mavc *a, const uint8_t *p, size_t n) { nal_each(p, n, keep_param, a); }
void mavc_avcc(mavc *a, const uint8_t *p, size_t n) {   // AVCDecoderConfigurationRecord (ISO 14496-15 5.2.4.1)
    if (n < 7 || p[0] != 1) { AVC_RED(a, "an avcC record of %zu bytes, version %d: ignored", n, n ? p[0] : -1); return; }
    size_t i = 5; int nsps = p[i++] & 31;
    for (int k = 0; k < nsps && i + 2 <= n; k++) { size_t l = (size_t)p[i] << 8 | p[i + 1]; i += 2; if (i + l > n) return; keep_param(a, p + i, l); i += l; }
    if (i >= n) return;
    int npps = p[i++];
    for (int k = 0; k < npps && i + 2 <= n; k++) { size_t l = (size_t)p[i] << 8 | p[i + 1]; i += 2; if (i + l > n) return; keep_param(a, p + i, l); i += l; }
}

static void format_read(mavc *a, AMediaFormat *f) {
    int32_t v;
    if (AMediaFormat_getInt32(f, "color-format", &v)) a->color = v;
    if (AMediaFormat_getInt32(f, "width", &v)) a->width = v;
    if (AMediaFormat_getInt32(f, "height", &v)) a->height = v;
    a->stride = AMediaFormat_getInt32(f, "stride", &v) && v > 0 ? v : a->width;
    a->slice = AMediaFormat_getInt32(f, "slice-height", &v) && v > 0 ? v : a->height;
    a->crop_l = AMediaFormat_getInt32(f, "crop-left", &v) ? v : 0;
    a->crop_t = AMediaFormat_getInt32(f, "crop-top", &v) ? v : 0;
    a->crop_r = AMediaFormat_getInt32(f, "crop-right", &v) ? v : a->width - 1;
    a->crop_b = AMediaFormat_getInt32(f, "crop-bottom", &v) ? v : a->height - 1;
    a->standard = AMediaFormat_getInt32(f, "color-standard", &v) ? v : 0;
    if (a->color != COLOR_NV12 && a->color != COLOR_I420) AVC_RED(a, "output colour format %#x is not read (only NV12 21 and I420 19): pictures stay black", a->color);
}
static int codec_open(mavc *a) {
    codec_close(a);
    a->codec = AMediaCodec_createDecoderByType("video/avc");
    if (!a->codec) { AVC_RED(a, "no video/avc decoder on this device"); return 0; }
    AMediaFormat *f = AMediaFormat_new();
    AMediaFormat_setString(f, "mime", "video/avc");
    AMediaFormat_setInt32(f, "width", 1920); AMediaFormat_setInt32(f, "height", 1080);   // the decoder takes the real size from the SPS and reports it in the output format
    AMediaFormat_setInt32(f, "color-format", 0x7F420888);   // COLOR_FormatYUV420Flexible: the decoder picks a YUV 4:2:0 layout and says which
    if (a->nsps) AMediaFormat_setBuffer(f, "csd-0", a->sps, a->nsps);
    if (a->npps) AMediaFormat_setBuffer(f, "csd-1", a->pps, a->npps);
    media_status_t st = AMediaCodec_configure(a->codec, f, NULL, NULL, 0);
    AMediaFormat_delete(f);
    if (st != AMEDIA_OK || AMediaCodec_start(a->codec) != AMEDIA_OK) { AVC_RED(a, "configure / start failed (%d)", (int)st); codec_close(a); return 0; }
    a->started = 1; a->dirty = 0; a->color = 0;
    return 1;
}
// One output buffer → a tightly packed NV12 picture of the crop rectangle
static void take_output(mavc *a, size_t idx, const AMediaCodecBufferInfo *info) {
    size_t cap = 0; uint8_t *b = AMediaCodec_getOutputBuffer(a->codec, idx, &cap);
    int w = a->crop_r - a->crop_l + 1, h = a->crop_b - a->crop_t + 1;
    if (b && info->size > 0 && w > 0 && h > 0 && (a->color == COLOR_NV12 || a->color == COLOR_I420) && a->nq < AVC_QMAX) {
        w &= ~1; h &= ~1;
        uint8_t *nv = malloc((size_t)w * h * 3 / 2);
        if (!nv) die("movie: AVC picture allocation failed");
        const uint8_t *base = b + info->offset; size_t st = (size_t)a->stride, sl = (size_t)a->slice;
        for (int y = 0; y < h; y++) memcpy(nv + (size_t)y * w, base + (size_t)(y + a->crop_t) * st + a->crop_l, (size_t)w);
        uint8_t *uv = nv + (size_t)w * h;
        if (a->color == COLOR_NV12) {
            const uint8_t *c = base + st * sl;
            for (int y = 0; y < h / 2; y++) memcpy(uv + (size_t)y * w, c + (size_t)(y + a->crop_t / 2) * st + (a->crop_l & ~1), (size_t)w);
        } else {
            const uint8_t *u = base + st * sl, *v = u + (st / 2) * (sl / 2);
            for (int y = 0; y < h / 2; y++) for (int x = 0; x < w / 2; x++) {
                size_t o = (size_t)(y + a->crop_t / 2) * (st / 2) + (size_t)(x + a->crop_l / 2);
                uv[(size_t)y * w + 2 * x] = u[o]; uv[(size_t)y * w + 2 * x + 1] = v[o];
            }
        }
        a->q[a->nq++] = (avc_pic){nv, w, h, info->presentationTimeUs};
    } else if (a->nq >= AVC_QMAX) AVC_RED(a, "more than %d pictures waiting: one dropped", AVC_QMAX);
    AMediaCodec_releaseOutputBuffer(a->codec, idx, false);
}
// Collect finished pictures; wait_us bounds the first wait
static void drain(mavc *a, int64_t wait_us) {
    while (a->started) {
        AMediaCodecBufferInfo info;
        ssize_t idx = AMediaCodec_dequeueOutputBuffer(a->codec, &info, wait_us);
        if (idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) { AMediaFormat *f = AMediaCodec_getOutputFormat(a->codec); if (f) { format_read(a, f); AMediaFormat_delete(f); } continue; }
        if (idx == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) continue;
        if (idx < 0) return;   // AMEDIACODEC_INFO_TRY_AGAIN_LATER or an error
        if (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) { a->eos_done = 1; AMediaCodec_releaseOutputBuffer(a->codec, (size_t)idx, false); return; }
        take_output(a, (size_t)idx, &info);
        wait_us = 0;
    }
}
// An input buffer, collecting pictures while the codec has none free (at most about 2 s)
static ssize_t input_slot(mavc *a) {
    for (int i = 0; i < 200; i++) {
        ssize_t idx = AMediaCodec_dequeueInputBuffer(a->codec, 10000);
        if (idx >= 0) return idx;
        drain(a, 0);
    }
    AVC_RED(a, "the decoder took no input for 2 s: an access unit is dropped");
    return -1;
}
int mavc_decode(mavc *a, const uint8_t *p, int n, int64_t pts_us) {
    if (n <= 0) return 0;
    if (n < 4 || !(!p[0] && !p[1] && (p[2] == 1 || (!p[2] && p[3] == 1)))) return -1;
    nal_each(p, (size_t)n, keep_param, a);   // parameter sets in the stream replace Configure's
    if (!movie_vt_wait(a->control)) return 0;
    if ((!a->started || a->dirty) && !codec_open(a)) return 0;
    if (a->eos_sent) { drain(a, 0); AMediaCodec_flush(a->codec); a->eos_sent = a->eos_done = 0; }
    ssize_t idx = input_slot(a);
    if (idx < 0) return 0;
    size_t cap = 0; uint8_t *in = AMediaCodec_getInputBuffer(a->codec, (size_t)idx, &cap);
    if (!in || cap < (size_t)n) { AVC_RED(a, "an access unit of %d bytes does not fit the input buffer (%zu)", n, cap); AMediaCodec_queueInputBuffer(a->codec, (size_t)idx, 0, 0, (uint64_t)pts_us, 0); return 0; }
    memcpy(in, p, (size_t)n);
    AMediaCodec_queueInputBuffer(a->codec, (size_t)idx, 0, (size_t)n, (uint64_t)pts_us, 0);
    drain(a, 0);
    return 0;
}
static void flush_all(mavc *a) {
    if (!a->started || a->eos_done) return;
    if (!a->eos_sent) {
        ssize_t idx = input_slot(a);
        if (idx < 0) return;
        AMediaCodec_queueInputBuffer(a->codec, (size_t)idx, 0, 0, 0, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
        a->eos_sent = 1;
    }
    for (int i = 0; i < 100 && !a->eos_done && a->nq < AVC_QMAX; i++) drain(a, 10000);
}
static avc_pic pop(mavc *a) { avc_pic p = a->q[0]; memmove(a->q, a->q + 1, (size_t)(a->nq - 1) * sizeof *a->q); a->nq--; return p; }
static uint8_t clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v; }
static void nv12_rgba(const avc_pic *p, int matrix, uint8_t *dst, int w, int h) {   // video range; BT.601 / BT.709 / BT.2020 (16.16 fixed point)
    int rv = matrix == 2 ? 117504 : matrix == 5 ? 110814 : 104597, gu = matrix == 2 ? 13954 : matrix == 5 ? 12366 : 25675,
        gv = matrix == 2 ? 34903 : matrix == 5 ? 42939 : 53279, bu = matrix == 2 ? 138453 : matrix == 5 ? 141384 : 132201;
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
        uint8_t *o = dst + ((size_t)y * w + x) * 4;
        if (x >= p->w || y >= p->h) { o[0] = o[1] = o[2] = 0; o[3] = 255; continue; }
        int Y = (p->nv12[(size_t)y * p->w + x] - 16) * 76309;
        const uint8_t *c = p->nv12 + (size_t)p->w * p->h + (size_t)(y / 2) * p->w + (x & ~1);
        int U = c[0] - 128, V = c[1] - 128;
        o[0] = clamp8((Y + rv * V + 32768) >> 16); o[1] = clamp8((Y - gu * U - gv * V + 32768) >> 16); o[2] = clamp8((Y + bu * U + 32768) >> 16); o[3] = 255;
    }
}
int mavc_take(mavc *a, int flush, uint8_t *nv12, int w, int h, int64_t *pts_us) {
    drain(a, 0);
    if (flush) flush_all(a);
    if (!a->nq) return 0;
    avc_pic p = pop(a);
    if (a->rgba) nv12_rgba(&p, matrix_of(a, p.h), nv12, w, h);
    else {   // NV12 of w x h: a smaller picture padded with black (Y 16, UV 128), a larger one cropped
        uint8_t *uv = nv12 + (size_t)w * h;
        for (int y = 0; y < h; y++) {
            int c = y < p.h ? (p.w < w ? p.w : w) : 0;
            if (c) memcpy(nv12 + (size_t)y * w, p.nv12 + (size_t)y * p.w, (size_t)c);
            memset(nv12 + (size_t)y * w + c, 16, (size_t)(w - c));
        }
        for (int y = 0; y < h / 2; y++) {
            int c = y < p.h / 2 ? (p.w < w ? p.w : w) : 0;
            if (c) memcpy(uv + (size_t)y * w, p.nv12 + (size_t)p.w * p.h + (size_t)y * p.w, (size_t)c);
            memset(uv + (size_t)y * w + c, 128, (size_t)(w - c));
        }
    }
    if (pts_us) *pts_us = p.pts;
    free(p.nv12);
    return 1;
}
int mavc_take_picture(mavc *a, int flush, mavc_picture *out) {
    if (a->rgba) return 0;
    free(a->held.nv12); a->held.nv12 = NULL;
    drain(a, 0);
    if (flush) flush_all(a);
    if (!a->nq) return 0;
    a->held = pop(a);
    *out = (mavc_picture){a->held.nv12, a->held.nv12 + (size_t)a->held.w * a->held.h, (size_t)a->held.w, (size_t)a->held.w, a->held.w, a->held.h,
                          matrix_of(a, a->held.h), a->held.pts};
    return 1;
}
