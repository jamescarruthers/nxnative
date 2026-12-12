// Linux / Android compat (dm/host/linux): AudioToolbox's AudioConverter for the one conversion the host asks for, AAC to PCM (hle_movie.c's md_aac_open / md_aac /
// md_reset), on the Fraunhofer FDK AAC decoder (dm/third_party/fdk-aac, built by Makefile.linux into gen/<TARGET>/fdk-aac/libfdk-aac.a). The same code on Linux and Android:
// the AAC test runs it under qemu exactly as the phone runs it. These definitions replace linux/audiotoolbox.c's weak stand-ins in the programs that link this file.
// What the caller relies on, as AudioToolbox does it:
//   AudioConverterNew       source kAudioFormatMPEG4AAC (rate, channels; 1024 frames a packet), destination interleaved packed signed 16-bit PCM with 1 to 8 channels. The
//                           decoder starts with an AAC-LC configuration made from the source format; the magic cookie replaces it. Anything else: [RED] and 'fmt?'
//   magic cookie            kAudioConverterDecompressionMagicCookie: an MPEG-4 ES descriptor (tag 3, then the decoder configuration, tag 4, with the AudioSpecificConfig, tag 5),
//                           as FFmpeg's AudioToolbox decoder and hle_movie.c build it, optionally after an esds box's version and flags; or a bare AudioSpecificConfig. One the
//                           decoder refuses: '!dat', and the configuration in effect stays
//   FillComplexBuffer       the pull model: the input procedure is asked for one packet at a time (with a packet description; several packets with descriptions are taken too),
//                           each packet is decoded into the destination, and what does not fit is kept for the next call. The fill ends when the destination is full, when the
//                           procedure returns an error (that status is returned, with the frames decoded so far: hle_movie.c's procedure returns 1 once its packet is used up),
//                           or when it gives no packet with noErr (the end of the stream: noErr, and the next fills give nothing until a reset).
//                           A packet the decoder cannot decode gives a concealed frame of the same length, so the stream keeps its timing, and the fill stops there with 'bada'
//   output                  every packet gives its frame at once (1024 frames for AAC-LC, 2048 for HE-AAC), from the first packet on: no priming is removed and no frame is held
//                           back, as the Mac test (t_movie_vpx's aac_flush) expects of AudioToolbox. Channels in AAC (MPEG) order, as AudioToolbox outputs them (5.1: C, L,
//                           R, Ls, Rs, LFE); a stream with more or fewer channels than the destination is mixed down or extended by the decoder. No DRC, loudness
//                           normalisation or limiter is applied (the limiter would also delay the output)
//   AudioConverterReset     the decoder starts afresh (a new decoder with the configuration in effect): a seek must not overlap the old position's tail
// Not done: sample rate conversion. A stream decoded at another rate than the destination's (an HE-AAC stream whose destination was given the core rate) is output at its own
// rate with a [RED] line. Profiles: AAC-LC, HE-AAC v1 (SBR), HE-AAC v2 (PS); the decoder also takes AAC-LD / ELD and USAC configurations, untested here.
#ifdef __APPLE__
#error "dm/host/linux is for Linux and Android builds only"
#endif
#include <AudioToolbox/AudioToolbox.h>
#include <aacdecoder_lib.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define AAC_RED_ONCE(...) do { static _Atomic int once_; if (!atomic_exchange(&once_, 1)) { flockfile(stderr); fprintf(stderr, "[dm] [RED] " __VA_ARGS__); fputc('\n', stderr); funlockfile(stderr); } } while (0)

_Static_assert(sizeof(INT_PCM) == sizeof(int16_t), "the FDK decoder is built with 16-bit output samples");
enum { MAX_CH = 8, MAX_FRAME = 4096, PCM_VALUES = MAX_CH * MAX_FRAME, MAX_ASC = 64 };

struct dm_audio_converter {
    HANDLE_AACDECODER dec;
    unsigned ch;                    // the destination's channels
    double rate;                    // the destination's rate
    UCHAR asc[MAX_ASC]; UINT asc_n; // the AudioSpecificConfig in effect
    INT_PCM *pcm;                   // the last frame decoded: pcm_frames frames of ch values, handed out from pcm_pos
    INT_PCM *mix;                   // made on a channel mismatch only, which the decoder's own mixing normally prevents
    unsigned pcm_frames, pcm_pos;
    int eos;                        // the input procedure gave no packet: nothing more until a reset
};

static const int asc_rates[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350};

// A decoder for the configuration, with the output the caller expects; NULL when the decoder refuses it
static HANDLE_AACDECODER dec_open(const UCHAR *asc, UINT n, unsigned ch) {
    HANDLE_AACDECODER h = aacDecoder_Open(TT_MP4_RAW, 1);
    if (!h) return NULL;
    aacDecoder_SetParam(h, AAC_PCM_OUTPUT_CHANNEL_MAPPING, 0);   // MPEG order, as AudioToolbox (the default, 1, is WAV order)
    aacDecoder_SetParam(h, AAC_PCM_LIMITER_ENABLE, 0);           // no limiter: it delays the output
    aacDecoder_SetParam(h, AAC_CONCEAL_METHOD, 1);               // noise substitution: the default, energy interpolation, holds every frame back by one
    aacDecoder_SetParam(h, AAC_DRC_REFERENCE_LEVEL, -1);         // no loudness normalisation or MPEG-4 DRC
    UCHAR *p = (UCHAR *)asc; UINT len = n;
    if (aacDecoder_ConfigRaw(h, &p, &len) != AAC_DEC_OK) { aacDecoder_Close(h); return NULL; }
    // the destination's channel count: a mono stream is duplicated, a multichannel one mixed down (the decoder refuses what it cannot do, and dec_frame then fits the channels)
    aacDecoder_SetParam(h, AAC_PCM_MIN_OUTPUT_CHANNELS, (INT)ch);
    aacDecoder_SetParam(h, AAC_PCM_MAX_OUTPUT_CHANNELS, (INT)ch);
    return h;
}

OSStatus AudioConverterNew(const AudioStreamBasicDescription *from, const AudioStreamBasicDescription *to, AudioConverterRef *out) {
    if (!from || !to || !out) return kAudio_ParamError;
    *out = NULL;
    int pcm16 = to->mFormatID == kAudioFormatLinearPCM && (to->mFormatFlags & kAudioFormatFlagIsSignedInteger) && !(to->mFormatFlags & (kAudioFormatFlagIsFloat |
                kAudioFormatFlagIsBigEndian | kAudioFormatFlagIsNonInterleaved)) && to->mBitsPerChannel == 16 && to->mChannelsPerFrame >= 1 && to->mChannelsPerFrame <= MAX_CH &&
                to->mBytesPerFrame == 2 * to->mChannelsPerFrame;
    if (from->mFormatID != kAudioFormatMPEG4AAC || !pcm16) {
        AAC_RED_ONCE("audio: AudioConverter from %#x to %#x (flags %#x, %u bits, %u channels) is not in the Linux build: only AAC to interleaved 16-bit PCM", from->mFormatID,
                     to->mFormatID, to->mFormatFlags, to->mBitsPerChannel, to->mChannelsPerFrame);
        return kAudioConverterErr_FormatNotSupported;
    }
    AudioConverterRef c = calloc(1, sizeof *c);
    if (c) c->pcm = malloc(PCM_VALUES * sizeof *c->pcm);
    if (!c || !c->pcm) { if (c) free(c); return kAudio_MemFullError; }
    c->ch = to->mChannelsPerFrame; c->rate = to->mSampleRate;
    // until a magic cookie comes: AAC-LC at the source's rate and channels (a channel configuration of 1 to 6; 8 channels is configuration 7)
    int fi = -1; for (int i = 0; i < 13; i++) if (asc_rates[i] == (int)from->mSampleRate) fi = i;
    unsigned sch = from->mChannelsPerFrame ? from->mChannelsPerFrame : c->ch, cc = sch == 8 ? 7 : sch <= 6 ? sch : 0;
    if (fi >= 0 && cc) {
        c->asc[0] = (UCHAR)(2 << 3 | fi >> 1); c->asc[1] = (UCHAR)((fi & 1) << 7 | cc << 3); c->asc_n = 2;
        c->dec = dec_open(c->asc, c->asc_n, c->ch);
    }
    *out = c;
    return noErr;
}

OSStatus AudioConverterDispose(AudioConverterRef c) {
    if (!c) return kAudio_ParamError;
    if (c->dec) aacDecoder_Close(c->dec);
    free(c->pcm); free(c->mix); free(c);
    return noErr;
}

OSStatus AudioConverterReset(AudioConverterRef c) {
    if (!c) return kAudio_ParamError;
    c->pcm_frames = c->pcm_pos = 0; c->eos = 0;
    if (!c->asc_n) return noErr;
    HANDLE_AACDECODER h = dec_open(c->asc, c->asc_n, c->ch);   // the configuration was taken once, so it is taken again
    if (!h) return kAudio_MemFullError;
    if (c->dec) aacDecoder_Close(c->dec);
    c->dec = h;
    return noErr;
}

// An MPEG-4 descriptor's length: up to four bytes of seven bits; the payload's offset in *at
static int descr(const UCHAR *p, UINT n, UINT *at, int tag, UINT *len) {
    UINT i = *at;
    if (i >= n || p[i++] != tag) return 0;
    UINT l = 0;
    for (int k = 0; k < 4; k++) { if (i >= n) return 0; UCHAR b = p[i++]; l = l << 7 | (b & 0x7f); if (!(b & 0x80)) break; }
    if (l > n - i) return 0;
    *at = i; *len = l;
    return 1;
}
// The AudioSpecificConfig in a magic cookie: an ES descriptor (after an esds box's four bytes of version and flags, when they are there) or a bare AudioSpecificConfig
static int cookie_asc(const UCHAR *p, UINT n, const UCHAR **asc, UINT *asc_n) {
    if (n > 4 && !p[0] && !p[1] && !p[2] && !p[3] && p[4] == 3) { p += 4; n -= 4; }
    if (n && p[0] != 3) {   // no ES descriptor: an AudioSpecificConfig, whose object type (its first five bits) is never 0
        if (!(p[0] >> 3) || n > MAX_ASC) return 0;
        *asc = p; *asc_n = n; return 1;
    }
    UINT at = 0, len;
    if (!descr(p, n, &at, 3, &len)) return 0;
    UINT end = at + len;
    if (len < 3) return 0;
    UCHAR fl = p[at + 2]; at += 3;                  // ES ID, then flags
    if (fl & 0x80) at += 2;                         // streamDependenceFlag: dependsOn_ES_ID
    if (fl & 0x40) { if (at >= end) return 0; at += 1 + p[at]; }   // URL_Flag: URL length and string
    if (fl & 0x20) at += 2;                         // OCRstreamFlag: OCR_ES_ID
    if (at >= end || !descr(p, end, &at, 4, &len) || len < 13) return 0;
    UCHAR oti = p[at];
    if (oti != 0x40 && (oti < 0x66 || oti > 0x68)) return 0;   // MPEG-4 audio, or MPEG-2 AAC (main, LC, SSR)
    UINT dend = at + len; at += 13;                 // objectTypeIndication, streamType, bufferSizeDB, maxBitrate, avgBitrate
    if (!descr(p, dend, &at, 5, &len) || !len || len > MAX_ASC) return 0;
    *asc = p + at; *asc_n = len;
    return 1;
}

OSStatus AudioConverterSetProperty(AudioConverterRef c, AudioConverterPropertyID id, UInt32 size, const void *data) {
    if (!c) return kAudio_ParamError;
    if (id != kAudioConverterDecompressionMagicCookie) {
        AAC_RED_ONCE("audio: AudioConverter property %#x is not implemented in the Linux build", id);
        return kAudioConverterErr_PropertyNotSupported;
    }
    const UCHAR *asc; UINT asc_n;
    if (!data || !cookie_asc(data, size, &asc, &asc_n)) return kAudioCodecUnsupportedFormatError;
    HANDLE_AACDECODER h = dec_open(asc, asc_n, c->ch);
    if (!h) return kAudioCodecUnsupportedFormatError;   // the decoder refuses this configuration: the one in effect stays
    if (c->dec) aacDecoder_Close(c->dec);
    c->dec = h; memcpy(c->asc, asc, asc_n); c->asc_n = asc_n;
    c->pcm_frames = c->pcm_pos = 0; c->eos = 0;
    return noErr;
}

// One packet into c->pcm (c->ch values a frame); noErr, or 'bada' with a concealed frame (or none, when the decoder cannot conceal either)
static OSStatus dec_frame(AudioConverterRef c, const UCHAR *data, UINT n) {
    UCHAR *p = (UCHAR *)data; UINT len = n, valid = n;
    OSStatus st = noErr;
    AAC_DECODER_ERROR e = aacDecoder_Fill(c->dec, &p, &len, &valid);
    if (e == AAC_DEC_OK) e = aacDecoder_DecodeFrame(c->dec, c->pcm, PCM_VALUES, 0);
    if (!IS_OUTPUT_VALID(e)) {   // nothing to show for this packet: a frame of concealment in its place
        st = kAudioCodecBadDataError;
        if (!IS_INIT_ERROR(e)) e = aacDecoder_DecodeFrame(c->dec, c->pcm, PCM_VALUES, AACDEC_CONCEAL);
        if (!IS_OUTPUT_VALID(e)) { c->pcm_frames = c->pcm_pos = 0; return st; }
    } else if (e != AAC_DEC_OK && IS_DECODE_ERROR(e)) st = kAudioCodecBadDataError;   // the frame is valid but concealed
    CStreamInfo *si = aacDecoder_GetStreamInfo(c->dec);
    if (!si || si->frameSize <= 0 || si->numChannels <= 0 || (unsigned)(si->frameSize * si->numChannels) > PCM_VALUES) { c->pcm_frames = c->pcm_pos = 0; return kAudioCodecBadDataError; }
    unsigned fr = (unsigned)si->frameSize, sch = (unsigned)si->numChannels;
    if (si->sampleRate != (INT)c->rate && c->rate > 0)
        AAC_RED_ONCE("audio: AAC decoded at %d Hz for a %.0f Hz destination: no sample rate conversion in the Linux build, output at the decoded rate", si->sampleRate, c->rate);
    if (sch != c->ch) {   // keep the first channels, silence for the missing ones
        AAC_RED_ONCE("audio: AAC decoded to %u channels for a %u-channel destination: the first channels are kept", sch, c->ch);
        if (!c->mix && !(c->mix = malloc(PCM_VALUES * sizeof *c->mix))) { c->pcm_frames = c->pcm_pos = 0; return kAudio_MemFullError; }
        memcpy(c->mix, c->pcm, (size_t)fr * sch * sizeof *c->mix);
        for (unsigned i = 0; i < fr; i++) for (unsigned k = 0; k < c->ch; k++) c->pcm[i * c->ch + k] = k < sch ? c->mix[i * sch + k] : 0;
    }
    c->pcm_frames = fr; c->pcm_pos = 0;
    return st;
}

OSStatus AudioConverterFillComplexBuffer(AudioConverterRef c, AudioConverterComplexInputDataProc proc, void *ud, UInt32 *io, AudioBufferList *out, AudioStreamPacketDescription *opd) {
    (void)opd;   // PCM has no packet descriptions
    if (!c || !proc || !io || !out) return kAudio_ParamError;
    if (out->mNumberBuffers != 1 || !out->mBuffers[0].mData) { *io = 0; return kAudioConverterErr_InvalidOutputSize; }
    if (!c->dec) { *io = 0; return kAudioConverterErr_FormatNotSupported; }   // no configuration the decoder took
    UInt32 bpf = 2 * c->ch, cap = out->mBuffers[0].mDataByteSize / bpf, got = 0;
    if (*io < cap) cap = *io;
    int16_t *dst = out->mBuffers[0].mData;
    OSStatus st = noErr;
    while (got < cap) {
        if (c->pcm_pos < c->pcm_frames) {   // what is left of the last frame first
            UInt32 n = c->pcm_frames - c->pcm_pos; if (n > cap - got) n = cap - got;
            memcpy(dst + (size_t)got * c->ch, c->pcm + (size_t)c->pcm_pos * c->ch, (size_t)n * bpf);
            got += n; c->pcm_pos += n;
            continue;
        }
        if (c->eos || st) break;
        UInt32 np = 1; AudioStreamPacketDescription *pd = NULL;
        AudioBufferList in = {1, {{c->ch, 0, NULL}}};
        OSStatus ps = proc(c, &np, &in, &pd, ud);
        if (ps) { st = ps; break; }   // the procedure's error ends the fill with what was decoded
        if (!np) { c->eos = 1; break; }
        if (np > 1 && !pd) { st = kAudioConverterErr_RequiresPacketDescriptionsError; break; }
        const UCHAR *base = in.mBuffers[0].mData;
        for (UInt32 k = 0; k < np && !st; k++) {
            UINT off = pd ? (UINT)pd[k].mStartOffset : 0, n = pd ? pd[k].mDataByteSize : in.mBuffers[0].mDataByteSize;
            if (!base || !n || off + n > in.mBuffers[0].mDataByteSize) { st = kAudioCodecBadDataError; break; }
            st = dec_frame(c, base + off, n);
            // a frame that does not fit waits for the next fill; with several packets, the later ones are decoded only once it is out
            while (c->pcm_pos < c->pcm_frames && got < cap) {
                UInt32 m = c->pcm_frames - c->pcm_pos; if (m > cap - got) m = cap - got;
                memcpy(dst + (size_t)got * c->ch, c->pcm + (size_t)c->pcm_pos * c->ch, (size_t)m * bpf);
                got += m; c->pcm_pos += m;
            }
            if (c->pcm_pos < c->pcm_frames && k + 1 < np) {
                AAC_RED_ONCE("audio: AudioConverter: %u packets in one input call did not fit the output; the later ones are dropped", (unsigned)np);
                break;
            }
        }
    }
    *io = got;
    out->mBuffers[0].mDataByteSize = got * bpf;
    return st;
}
