// The Linux / Android AudioConverter (linux/aac_linux.c on dm/third_party/fdk-aac) as hle_movie.c uses it, on synthetic AAC: tones and a sweep encoded by ffmpeg (AAC-LC) and by
// the FDK encoder (HE-AAC v1 / v2), made by aac/make_fixtures.py; no recorded or game audio. Runs from dm/host/tests (the fixtures are read from aac/).
// Checks: every packet gives its whole frame at once, from the first (1024 frames, 2048 with SBR), as the Mac test t_movie_vpx expects of AudioToolbox; the decoded signal against
// the one encoded (the delay the encoder reports, the level, each channel's own tone, so the channel order: AAC's, C L R Ls Rs LFE for 5.1); the cookie forms; a reset (and
// hle_movie.c's Flush) restarting the decoder; the end of the stream; partial output; several packets per input call; mixing to the destination's channels; and the error paths
// (a corrupt, truncated or empty packet gives a concealed frame and 'bada'; a cookie the decoder refuses gives '!dat' and keeps the configuration; unsupported conversions).
#include "../hle.h"
#undef HLE_FORCE
#define HLE_FORCE(mangled, why, ret, cname, ...) static ret cname(__VA_ARGS__)
#include "../hle_movie.c"
#include <assert.h>
#include <math.h>

uint64_t now_ns(void) { return 1000000000ull; }
__thread _Atomic int dm_host_work;   // hle_thread.c
void dm_host_lock(pthread_mutex_t *m) { pthread_mutex_lock(m); }
void *dm_guest_thread_spawn(void (*fn)(void *), void *arg, int prio, size_t stack_size) { (void)fn; (void)arg; (void)prio; (void)stack_size; return NULL; }
void mavc_drop(mavc *a) { (void)a; }
module_t *module_of(const void *p) { (void)p; return NULL; }
void *guest_sym(const char *name) { (void)name; return NULL; }

static int failures;
#define EXPECT(cond, ...) do { if (!(cond)) { failures++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); putchar('\n'); } } while (0)

// ---- fixtures (aac/make_fixtures.py writes them; the layout is described there) ----
typedef struct {
    const char *name;
    uint32_t rate, ch, asc_n, delay, frames_in, npk, per, kind, freq[8], amp[8];
    uint8_t asc[64], *pk[64]; uint32_t pk_n[64];
    uint8_t *file;
} fixture;
static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static void load(fixture *f, const char *name) {
    char path[256]; snprintf(path, sizeof path, "aac/%s.aacfx", name);
    FILE *fp = fopen(path, "rb"); if (!fp) { printf("cannot open %s (run from dm/host/tests)\n", path); exit(1); }
    fseek(fp, 0, SEEK_END); long n = ftell(fp); fseek(fp, 0, SEEK_SET);
    memset(f, 0, sizeof *f); f->name = name; f->file = malloc((size_t)n);
    assert(f->file && fread(f->file, 1, (size_t)n, fp) == (size_t)n); fclose(fp);
    const uint8_t *p = f->file; assert(!memcmp(p, "DMAACFX1", 8)); p += 8;
    uint32_t *h[8] = {&f->rate, &f->ch, &f->asc_n, &f->delay, &f->frames_in, &f->npk, &f->per, &f->kind};
    for (int i = 0; i < 8; i++, p += 4) *h[i] = rd32(p);
    for (int c = 0; c < 8; c++, p += 8) { f->freq[c] = rd32(p); f->amp[c] = rd32(p + 4); }
    assert(f->asc_n <= sizeof f->asc && f->npk <= 64 && f->ch <= 8); memcpy(f->asc, p, f->asc_n); p += f->asc_n;
    for (uint32_t i = 0; i < f->npk; i++) { f->pk_n[i] = rd32(p); f->pk[i] = (uint8_t *)p + 4; p += 4 + f->pk_n[i]; }
    assert(p == f->file + n);
}
static double ref(const fixture *f, unsigned c, long i) {   // the encoded signal, as make_fixtures.py computes it
    if (i < 0 || i >= (long)f->frames_in) return 0;
    double t = (double)i / f->rate, ph;
    if (f->kind == 1) { double f0 = f->freq[c] & 0xffff, f1 = f->freq[c] >> 16; ph = 2 * M_PI * (f0 * t + (f1 - f0) * t * t / (2.0 * f->frames_in / f->rate)); }
    else ph = 2 * M_PI * f->freq[c] * t;
    return f->amp[c] * sin(ph);
}

// ---- the pull model: one packet (or several, with descriptions) per input call ----
typedef struct { const fixture *f; uint32_t next, end, per_call; int eos_after; uint8_t *override; uint32_t override_n; AudioStreamPacketDescription pd[8]; int calls; uint8_t join[65536]; } feeder;
static OSStatus feed(AudioConverterRef c, UInt32 *np, AudioBufferList *bl, AudioStreamPacketDescription **pd, void *ud) {
    (void)c; feeder *s = ud; s->calls++;
    if (s->override) {   // one given packet (a corrupt or empty one)
        bl->mBuffers[0].mData = s->override; bl->mBuffers[0].mDataByteSize = s->override_n;
        s->pd[0] = (AudioStreamPacketDescription){0, 0, s->override_n}; if (pd) *pd = s->pd; *np = 1; s->override = NULL; return 0;
    }
    if (s->next >= s->end) { *np = 0; return s->eos_after ? 0 : 1; }   // 1: this call's packets are used up (hle_movie.c's way); 0 packets with noErr: the end of the stream
    uint32_t k = 0, off = 0;
    while (k < s->per_call && s->next < s->end) {   // several packets back to back in one buffer, each with its description
        memcpy(s->join + off, s->f->pk[s->next], s->f->pk_n[s->next]);
        s->pd[k] = (AudioStreamPacketDescription){off, 0, s->f->pk_n[s->next]}; off += s->f->pk_n[s->next]; k++; s->next++;
    }
    bl->mBuffers[0].mData = s->join; bl->mBuffers[0].mDataByteSize = off; if (pd) *pd = s->pd;
    *np = k; return 0;
}
static AudioConverterRef open_conv(const fixture *f, unsigned out_ch, int cookie) {   // cookie: 0 none, 1 ES descriptor (as hle_movie.c builds it), 2 esds box payload, 3 bare config
    AudioStreamBasicDescription in = {.mSampleRate = f->rate, .mFormatID = kAudioFormatMPEG4AAC, .mFramesPerPacket = 1024, .mChannelsPerFrame = f->ch};
    AudioStreamBasicDescription out = {.mSampleRate = f->rate, .mFormatID = kAudioFormatLinearPCM, .mFormatFlags = kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked,
                                       .mBytesPerPacket = 2 * out_ch, .mFramesPerPacket = 1, .mBytesPerFrame = 2 * out_ch, .mChannelsPerFrame = out_ch, .mBitsPerChannel = 16};
    AudioConverterRef c = NULL; assert(!AudioConverterNew(&in, &out, &c) && c);
    uint8_t ck[128], *p = ck + 4; unsigned an = f->asc_n;
    memset(ck, 0, 4);
    p = esds_descr(p, 3, 3 + 5 + 13 + 5 + an); *p++ = 0; *p++ = 0; *p++ = 0;
    p = esds_descr(p, 4, 13 + 5 + an); *p++ = 0x40; *p++ = 0x15; memset(p, 0, 11); p += 11;
    p = esds_descr(p, 5, an); memcpy(p, f->asc, an); p += an;
    OSStatus st = noErr;
    if (cookie == 1) st = AudioConverterSetProperty(c, kAudioConverterDecompressionMagicCookie, (UInt32)(p - ck - 4), ck + 4);
    if (cookie == 2) st = AudioConverterSetProperty(c, kAudioConverterDecompressionMagicCookie, (UInt32)(p - ck), ck);
    if (cookie == 3) st = AudioConverterSetProperty(c, kAudioConverterDecompressionMagicCookie, an, f->asc);
    EXPECT(!st, "%s: cookie form %d refused (%d)", f->name, cookie, (int)st);
    return c;
}
// fill up to cap frames; the status in *st
static UInt32 fill(AudioConverterRef c, feeder *s, int16_t *dst, UInt32 cap, unsigned ch, OSStatus *st) {
    UInt32 n = cap; AudioBufferList ob = {1, {{ch, cap * 2 * ch, dst}}};
    *st = AudioConverterFillComplexBuffer(c, feed, s, &n, &ob, NULL);
    assert(ob.mBuffers[0].mDataByteSize == n * 2 * ch);
    return n;
}
// every packet in turn, one fill each, as md_aac does; the whole output in *pcm (frames returned)
static long decode_all(const fixture *f, AudioConverterRef c, unsigned ch, int16_t **pcm) {
    *pcm = malloc((size_t)f->npk * 4096 * ch * 2); long total = 0;
    for (uint32_t i = 0; i < f->npk; i++) {
        feeder s = {.f = f, .next = i, .end = i + 1, .per_call = 1}; OSStatus st;
        UInt32 n = fill(c, &s, *pcm + total * ch, 8192, ch, &st);
        EXPECT(st == 1, "%s packet %u: status %d, expected the input procedure's 1", f->name, i, (int)st);
        EXPECT(n == f->per, "%s packet %u: %u frames, expected %u", f->name, i, n, f->per);
        total += n;
    }
    return total;
}

// ---- signal checks ----
static double snr_db(const fixture *f, const int16_t *pcm, unsigned ch, unsigned c, long lag, long a, long b) {   // decoded[i + lag] against ref[i], i in [a, b)
    double s = 0, e = 0;
    for (long i = a; i < b; i++) { double r = ref(f, c, i), d = pcm[(i + lag) * ch + c]; s += r * r; e += (d - r) * (d - r); }
    return 10 * log10(s / (e > 1e-9 ? e : 1e-9));
}
static double tone(const int16_t *pcm, unsigned ch, unsigned c, long a, long b, double hz, double rate, double *rms) {   // the share of the channel's power at hz; its RMS
    double cs = 0, sn = 0, pw = 0; long n = b - a;
    for (long i = a; i < b; i++) { double x = pcm[i * ch + c], w = 2 * M_PI * hz * i / rate; cs += x * cos(w); sn += x * sin(w); pw += x * x; }
    double amp = 2 * sqrt(cs * cs + sn * sn) / n; *rms = sqrt(pw / n);
    return pw > 0 ? (amp * amp / 2) / (pw / n) : 0;
}
static void check_signal(const fixture *f, const int16_t *pcm, long frames, unsigned ch, double min_snr, double rms_db, const char *what) {
    EXPECT(frames == (long)f->npk * f->per, "%s: %ld frames decoded, expected %u packets of %u", f->name, frames, f->npk, f->per);
    long a = 2048, b = (long)f->frames_in - 2048;   // the steady part of the signal
    EXPECT(f->delay + b <= frames, "%s: the delayed signal does not fit the output", f->name);
    if (f->kind == 1) {   // a sweep: its delay can be found, and must be the encoder's
        long best = -1; double bs = -1e9;
        for (long lag = 0; lag <= 4096; lag++) { double s = snr_db(f, pcm, ch, 0, lag, a, b); if (s > bs) { bs = s; best = lag; } }
        EXPECT(best == (long)f->delay, "%s: the sweep arrives %ld frames late, the encoder said %u", f->name, best, f->delay);
    }
    for (unsigned c = 0; c < ch; c++) {
        double s = snr_db(f, pcm, ch, c, f->delay, a, b);
        EXPECT(s >= min_snr, "%s channel %u: SNR %.1f dB at the encoder's delay, below %.1f", f->name, c, s, min_snr);
        double rms, want = f->amp[c] / sqrt(2.0), err;
        if (f->kind == 0) {
            double share = tone(pcm, ch, c, f->delay + a, f->delay + b, f->freq[c], f->rate, &rms);
            EXPECT(share >= 0.9, "%s channel %u: %.0f%% of its power at its own %u Hz", f->name, c, share * 100, f->freq[c]);
            for (unsigned o = 0; o < ch; o++) if (f->freq[o] != f->freq[c]) {   // another channel's tone here: the channels are in the wrong order
                double r2, other = tone(pcm, ch, c, f->delay + a, f->delay + b, f->freq[o], f->rate, &r2);
                EXPECT(other < 0.02, "%s channel %u: %.1f%% of its power at channel %u's %u Hz", f->name, c, other * 100, o, f->freq[o]);
            }
        } else { double pw = 0; for (long i = f->delay + a; i < f->delay + b; i++) pw += (double)pcm[i * ch + c] * pcm[i * ch + c]; rms = sqrt(pw / (b - a)); }
        err = 20 * log10(rms / want);
        EXPECT(fabs(err) <= rms_db, "%s channel %u: RMS %.0f, expected %.0f (%+.2f dB)", f->name, c, rms, want, err);
        printf("  %s channel %u: SNR %.1f dB, level %+.2f dB\n", f->name, c, s, err);
    }
    printf("%s: %ld frames in %u packets of %u (%s), signal as encoded\n", f->name, frames, f->npk, f->per, what);
}

static void decode_fixture(const char *name, int cookie, double min_snr, double rms_db) {
    fixture f; load(&f, name);
    AudioConverterRef c = open_conv(&f, f.ch, cookie);
    int16_t *pcm; long n = decode_all(&f, c, f.ch, &pcm);
    static const char *forms[] = {"no cookie", "ES descriptor cookie", "esds box cookie", "AudioSpecificConfig cookie"};
    check_signal(&f, pcm, n, f.ch, min_snr, rms_db, forms[cookie]);
    assert(!AudioConverterDispose(c)); free(pcm); free(f.file);
}

// Reset restarts the decoder: the first packet after it gives what the first packet gave; without it, the old position's overlap shows
static void reset_and_eos(void) {
    fixture f; load(&f, "lc_stereo_48k");
    AudioConverterRef c = open_conv(&f, 2, 1);
    static int16_t first[2048 * 2], again[2048 * 2], buf[8192 * 2]; OSStatus st;
    feeder s = {.f = &f, .next = 0, .end = 1, .per_call = 1};
    assert(fill(c, &s, first, 4096, 2, &st) == 1024 && st == 1);
    for (uint32_t i = 1; i < 6; i++) { feeder t = {.f = &f, .next = i, .end = i + 1, .per_call = 1}; assert(fill(c, &t, buf, 4096, 2, &st) == 1024); }
    feeder z = {.f = &f, .next = 0, .end = 1, .per_call = 1};
    assert(fill(c, &z, again, 4096, 2, &st) == 1024);
    EXPECT(memcmp(first, again, sizeof first), "packet 0 again without a reset gave the same samples: no overlap kept?");
    for (int r = 0; r < 3; r++) {
        assert(!AudioConverterReset(c));
        feeder y = {.f = &f, .next = 0, .end = 1, .per_call = 1};
        EXPECT(fill(c, &y, again, 4096, 2, &st) == 1024 && !memcmp(first, again, sizeof first), "reset %d: packet 0 does not give its first samples again", r);
    }
    // the end of the stream: the input procedure gives no packet with noErr; the fill returns noErr with what it decoded, and the next fills give nothing without asking
    assert(!AudioConverterReset(c));
    feeder e = {.f = &f, .next = 0, .end = 3, .per_call = 1, .eos_after = 1};
    UInt32 n = fill(c, &e, buf, 8192, 2, &st);
    EXPECT(n == 3 * 1024 && st == noErr, "end of stream: %u frames, status %d (expected 3072, 0)", n, (int)st);
    e.next = 0; e.calls = 0;
    n = fill(c, &e, buf, 8192, 2, &st);
    EXPECT(n == 0 && st == noErr && e.calls == 0, "after the end of the stream: %u frames, status %d, %d input calls (expected 0, 0, 0)", n, (int)st, e.calls);
    assert(!AudioConverterReset(c));
    feeder y = {.f = &f, .next = 0, .end = 1, .per_call = 1};
    EXPECT(fill(c, &y, again, 4096, 2, &st) == 1024 && !memcmp(first, again, sizeof first), "a reset after the end of the stream does not start again");
    puts("reset: the first packet gives its first samples again (three resets in a row); without one the overlap shows; the end of the stream ends fills until a reset");
    assert(!AudioConverterDispose(c)); free(f.file);
}

// A destination smaller than a frame keeps the rest for the next fill; several packets in one input call (with descriptions) are all decoded
static void partial_and_batched(void) {
    fixture f; load(&f, "lc_stereo_48k");
    AudioConverterRef whole = open_conv(&f, 2, 1), part = open_conv(&f, 2, 1), batch = open_conv(&f, 2, 1);
    int16_t *ref_pcm; long n = decode_all(&f, whole, 2, &ref_pcm);
    int16_t *pcm = calloc((size_t)n * 2, sizeof *pcm); OSStatus st;
    feeder s = {.f = &f, .next = 0, .end = f.npk, .per_call = 1};
    long got = 0, fills = 0; UInt32 k;
    while ((k = fill(part, &s, pcm + got * 2, 700, 2, &st)) > 0) { got += k; fills++; EXPECT(st == noErr || st == 1, "partial fills: status %d", (int)st); }
    EXPECT(got == n && !memcmp(pcm, ref_pcm, (size_t)n * 4), "700-frame fills: %ld frames in %ld fills, %s", got, fills, got == n ? "different samples" : "a different length");
    memset(pcm, 0, (size_t)n * 4);
    feeder b = {.f = &f, .next = 0, .end = f.npk, .per_call = 4};
    got = 0;
    while ((k = fill(batch, &b, pcm + got * 2, 4 * 1024, 2, &st)) > 0) got += k;
    EXPECT(got == n && !memcmp(pcm, ref_pcm, (size_t)n * 4), "four packets per input call: %ld frames, expected the same %ld as one at a time", got, n);
    printf("partial output: 700-frame fills (%ld of them) and four packets per input call give the same %ld frames as one packet per fill\n", fills, n);
    AudioConverterDispose(whole); AudioConverterDispose(part); AudioConverterDispose(batch); free(ref_pcm); free(pcm); free(f.file);
}

// The destination's channel count: a mono stream is duplicated, a stereo one mixed down
static void channel_mixing(void) {
    fixture m; load(&m, "lc_mono_44k");
    AudioConverterRef c = open_conv(&m, 2, 1); int16_t *pcm; long n = decode_all(&m, c, 2, &pcm);
    int same = 1; for (long i = 0; i < n; i++) same &= pcm[2 * i] == pcm[2 * i + 1];
    EXPECT(n == (long)m.npk * 1024 && same, "mono stream to a stereo destination: %ld frames, channels %s", n, same ? "equal" : "differ");
    AudioConverterDispose(c); free(pcm); free(m.file);
    fixture s; load(&s, "lc_stereo_48k");
    c = open_conv(&s, 1, 1); n = decode_all(&s, c, 1, &pcm);
    double r1, r2, a = tone(pcm, 1, 0, s.delay + 2048, s.delay + s.frames_in - 2048, 440, 48000, &r1), b = tone(pcm, 1, 0, s.delay + 2048, s.delay + s.frames_in - 2048, 1000, 48000, &r2);
    EXPECT(n == (long)s.npk * 1024 && a > 0.5 && b > 0.05 && a + b > 0.95, "stereo stream to a mono destination: %ld frames, %.0f%% at 440 Hz and %.0f%% at 1000 Hz", n, a * 100, b * 100);
    printf("mixing: a mono stream fills both channels of a stereo destination; a stereo one is mixed down (440 Hz %.0f%%, 1000 Hz %.0f%% of the power)\n", a * 100, b * 100);
    AudioConverterDispose(c); free(pcm); free(s.file);
}

// A packet the decoder cannot use gives a concealed frame of the same length and 'bada'; the stream goes on
static void bad_packets(void) {
    fixture f; load(&f, "lc_stereo_48k");
    AudioConverterRef c = open_conv(&f, 2, 1);
    static int16_t buf[8192 * 2]; OSStatus st;
    for (uint32_t i = 0; i < 8; i++) { feeder s = {.f = &f, .next = i, .end = i + 1, .per_call = 1}; fill(c, &s, buf, 4096, 2, &st); }
    static uint8_t junk[600]; for (unsigned i = 0; i < sizeof junk; i++) junk[i] = (uint8_t)(i * 151u + 7);
    struct { const char *what; uint8_t *p; uint32_t n; } bad[] = {{"corrupt", junk, sizeof junk}, {"truncated", f.pk[8], f.pk_n[8] / 3}, {"empty", f.pk[8], 0}};
    for (unsigned k = 0; k < 3; k++) {
        feeder s = {.f = &f, .override = bad[k].p, .override_n = bad[k].n};
        UInt32 n = fill(c, &s, buf, 4096, 2, &st);
        EXPECT(st == kAudioCodecBadDataError && (n == 1024 || (!bad[k].n && n == 0)), "%s packet: %u frames, status %d (expected 1024 concealed frames and 'bada')", bad[k].what, n, (int)st);
        printf("%s packet: %u frames, status 'bada'\n", bad[k].what, n);
    }
    // the stream recovers: the packets after the bad ones come out as a decoder that never saw them gives them, once the concealment has faded out
    AudioConverterRef clean = open_conv(&f, 2, 1); int16_t *want; decode_all(&f, clean, 2, &want); AudioConverterDispose(clean);
    static int16_t got[4096 * 2]; double snr = 0; uint32_t first_clean = 0;
    for (uint32_t i = 9; i < f.npk; i++) {
        feeder s = {.f = &f, .next = i, .end = i + 1, .per_call = 1}; UInt32 n = fill(c, &s, got, 4096, 2, &st);
        EXPECT(n == 1024 && st == 1, "packet %u after the bad ones: %u frames, status %d", i, n, (int)st);
        double sp = 0, e = 0; for (unsigned k = 0; k < 2048; k++) { double w = want[(size_t)i * 2048 + k]; sp += w * w; e += (got[k] - w) * (got[k] - w); }
        snr = e > 0 ? 10 * log10(sp / e) : 99;
        if (snr >= 40 && !first_clean) first_clean = i;
        if (snr < 40) first_clean = 0;
    }
    EXPECT(first_clean && first_clean <= f.npk - 2, "after the bad packets the output does not settle on the clean decode (last packet %.1f dB)", snr);
    printf("after the bad packets (packet 8): from packet %u on the output is the clean decode's (last packet %.1f dB)\n", first_clean, snr);
    AudioConverterDispose(c); free(want); free(f.file);
}

// Cookies the decoder refuses: '!dat', and the configuration in effect stays. Conversions and properties not in the Linux build: 'fmt?' and 'prop'
static void refusals(void) {
    fixture f; load(&f, "lc_stereo_48k");
    AudioConverterRef c = open_conv(&f, 2, 1);
    static const uint8_t aot0[] = {0x01, 0x90}, main_aot[] = {0x09, 0x90}, short_esds[] = {0x03, 0x80, 0x80, 0x80, 0x10, 0, 0},
        mp3_esds[] = {0x03, 0x19, 0, 0, 0, 0x04, 0x11, 0x6b, 0x15, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x05, 0x02, 0x11, 0x90}, junk_asc[] = {0xf8, 0xff, 0xff, 0xff};
    struct { const char *what; const uint8_t *p; UInt32 n; } bad[] = {{"object type 0", aot0, 2}, {"AAC Main", main_aot, 2}, {"a cut ES descriptor", short_esds, sizeof short_esds},
        {"an MP3 ES descriptor", mp3_esds, sizeof mp3_esds}, {"an escape object type with no more bits", junk_asc, sizeof junk_asc}, {"nothing", aot0, 0}};
    for (unsigned k = 0; k < sizeof bad / sizeof *bad; k++) {
        OSStatus st = AudioConverterSetProperty(c, kAudioConverterDecompressionMagicCookie, bad[k].n, bad[k].p);
        EXPECT(st == kAudioCodecUnsupportedFormatError, "cookie with %s: status %d, expected '!dat'", bad[k].what, (int)st);
    }
    int16_t *pcm; long n = decode_all(&f, c, 2, &pcm);   // the configuration in effect still decodes
    check_signal(&f, pcm, n, 2, 15, 1.5, "after six refused cookies");
    free(pcm);
    EXPECT(AudioConverterSetProperty(c, 0x70726d6du, 4, "abcd") == kAudioConverterErr_PropertyNotSupported, "an unknown property is not 'prop'");
    AudioBufferList two = {2, {{2, 4096, pcm}}}; UInt32 io = 100;
    EXPECT(AudioConverterFillComplexBuffer(c, feed, NULL, &io, &two, NULL) == kAudioConverterErr_InvalidOutputSize && io == 0, "a two-buffer destination is not 'insz'");
    AudioConverterDispose(c);
    AudioStreamBasicDescription aac = {.mSampleRate = 48000, .mFormatID = kAudioFormatMPEG4AAC, .mFramesPerPacket = 1024, .mChannelsPerFrame = 2};
    AudioStreamBasicDescription fl = {.mSampleRate = 48000, .mFormatID = kAudioFormatLinearPCM, .mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked,
                                      .mBytesPerPacket = 8, .mFramesPerPacket = 1, .mBytesPerFrame = 8, .mChannelsPerFrame = 2, .mBitsPerChannel = 32};
    AudioStreamBasicDescription s16 = {.mSampleRate = 48000, .mFormatID = kAudioFormatLinearPCM, .mFormatFlags = kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked,
                                       .mBytesPerPacket = 4, .mFramesPerPacket = 1, .mBytesPerFrame = 4, .mChannelsPerFrame = 2, .mBitsPerChannel = 16};
    AudioConverterRef x = (AudioConverterRef)1;
    EXPECT(AudioConverterNew(&aac, &fl, &x) == kAudioConverterErr_FormatNotSupported && !x, "AAC to float PCM is not refused");
    x = (AudioConverterRef)1;
    EXPECT(AudioConverterNew(&s16, &aac, &x) == kAudioConverterErr_FormatNotSupported && !x, "an AAC encoder is not refused");
    // no cookie: AAC-LC from the source format, which is this stream's configuration
    AudioConverterRef d = open_conv(&f, 2, 0); n = decode_all(&f, d, 2, &pcm);
    check_signal(&f, pcm, n, 2, 15, 1.5, "no cookie: AAC-LC from the source format");
    AudioConverterDispose(d); free(pcm); free(f.file);
    puts("refusals: six cookies '!dat' with the configuration kept; an unknown property 'prop'; a two-buffer destination 'insz'; float output and encoding 'fmt?'");
}

// hle_movie.c's own path (md_aac, its input procedure and cookie, Flush), as t_movie_vpx's aac_flush checks it on the Mac
static void movie_path(const char *name, int rate_from_configure) {
    fixture f; load(&f, name);
    mdec_t d = {.type = MD_TYPE_AAC, .nout = MD_NOUT_AAC, .started = 1, .ch = (int)f.ch, .rate = rate_from_configure ? (int)f.rate : 0};
    d.vhdr[0] = f.asc; d.vhdr_n[0] = (int)f.asc_n;
    pthread_mutex_init(&d.dmu, NULL); pthread_mutex_init(&d.mu, NULL);
    int16_t *pcm = malloc((size_t)f.npk * f.per * f.ch * 2); long got = 0;
    static uint8_t first[2048 * 8 * 2]; size_t first_n = 0;
    for (uint32_t i = 0; i < f.npk; i++) {
        EXPECT(md_aac(&d, f.pk[i], (int)f.pk_n[i], 0), "%s: md_aac gave nothing for packet %u", name, i);
        EXPECT(d.out[0].bytes == (size_t)f.per * f.ch * 2, "%s packet %u: %zu bytes, expected %u", name, i, d.out[0].bytes, f.per * f.ch * 2);
        memcpy(pcm + got * f.ch, d.out[0].frm, d.out[0].bytes); got += (long)(d.out[0].bytes / (2 * f.ch));
        if (!i) { first_n = d.out[0].bytes; memcpy(first, d.out[0].frm, first_n); }
    }
    check_signal(&f, pcm, got, f.ch, f.per == 1024 ? 15 : 8, f.per == 1024 ? 1.5 : 3, "hle_movie.c's md_aac");
    assert(md_aac(&d, f.pk[0], (int)f.pk_n[0], 0));
    EXPECT(d.out[0].bytes == first_n && memcmp(first, d.out[0].frm, first_n), "%s: packet 0 again without a Flush kept no overlap", name);
    void *self[2] = {NULL, &d};
    for (int r = 0; r < 3; r++) {
        assert(!h_movie_Flush(self));
        assert(md_aac(&d, f.pk[0], (int)f.pk_n[0], 0));
        EXPECT(d.out[0].bytes == first_n && !memcmp(first, d.out[0].frm, first_n), "%s: Flush %d does not restart the decoder", name, r);
    }
    printf("%s through md_aac: every packet one output of %u frames; Flush (three in a row) restarts with the first packet's samples\n", name, f.per);
    AudioConverterDispose(d.aac); free(d.out[0].frm); free(pcm);
    pthread_mutex_destroy(&d.dmu); pthread_mutex_destroy(&d.mu); free(f.file);
}

int main(void) {
    decode_fixture("lc_mono_44k", 1, 15, 1.5);      // AAC-LC, mono, 44.1 kHz, a sweep: its delay is found and must be the encoder's 1024
    decode_fixture("lc_stereo_48k", 2, 15, 1.5);    // AAC-LC, stereo, 48 kHz: 440 Hz left, 1000 Hz right
    decode_fixture("lc_51_48k", 3, 15, 1.5);        // AAC-LC, 5.1: a tone per channel, so the order (C, L, R, Ls, Rs, LFE)
    decode_fixture("he_stereo_48k", 1, 8, 3);       // HE-AAC v1 (SBR): 2048 frames a packet at 48 kHz
    decode_fixture("hev2_stereo_44k", 3, 3, 3);     // HE-AAC v2 (SBR and parametric stereo): one tone, panned
    reset_and_eos();
    partial_and_batched();
    channel_mixing();
    bad_packets();
    refusals();
    movie_path("lc_stereo_48k", 1);
    movie_path("lc_51_48k", 0);       // the rate and channels from the AudioSpecificConfig, as md_aac_open takes them without Configure's
    movie_path("he_stereo_48k", 1);   // HE-AAC with Configure's sample rate, the output rate
    if (failures) { printf("%d checks failed\n", failures); return 1; }
    puts("AAC on the Linux AudioConverter: all checks passed");
    return 0;
}
