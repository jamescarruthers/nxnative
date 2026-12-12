// Linux / Android compat (dm/host/linux): the AudioToolbox subset of include/AudioToolbox/AudioToolbox.h. Linked into every Linux program by cc.sh, as compat.c is.
// The output AudioUnit pulls its render callback from the device's thread, in the client's format (the stream format set on its input scope):
//   Android: an AAudio stream (API 26+) in that format, low-latency and shared, asking for the unit's BufferFrameSize frames per callback (hle_audio.c asks 5 ms). A stream
//            the system disconnects (a headset unplugged, another route) stops calling back; its CurrentDevice listeners are told from a helper thread, and the next
//            AudioOutputUnitStart (hle_audio.c's watchdog retries a unit that stopped calling back) opens a new stream on the new route.
//   Linux:   no sound device: a clock thread pulls BufferFrameSize frames at the stream's rate and discards them, so a unit started with DM_AUDIO=1 consumes the game's
//            PCM at the real-time rate exactly as the silent sink does, with a [RED] line when it starts.
// AudioOutputUnitStop returns once the device thread no longer calls back, as Core Audio's does.
// AudioConverter: only weak stand-ins that refuse every conversion; the AAC decoder is linux/aac_linux.c (end of this file).
#ifdef __APPLE__
#error "dm/host/linux is for Linux and Android builds only"
#endif
#include <AudioToolbox/AudioToolbox.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef __ANDROID__
#include <aaudio/AAudio.h>
#endif

#define RED_ONCE(...) do { static _Atomic int once_; if (!atomic_exchange(&once_, 1)) { flockfile(stderr); fprintf(stderr, "[dm] [RED] " __VA_ARGS__); fputc('\n', stderr); funlockfile(stderr); } } while (0)
#define NOTE(...) do { flockfile(stderr); fprintf(stderr, "[dm] " __VA_ARGS__); fputc('\n', stderr); funlockfile(stderr); } while (0)

enum { DEVICE_ID = 2, DEVICE_RATE = 48000, DEVICE_CHANNELS = 2, MIN_FRAMES = 32, MAX_FRAMES = 4096, MAX_LISTENERS = 8 };
#ifdef __ANDROID__
static const char k_device_name[] = "AAudio default output";
#else
static const char k_device_name[] = "no sound device (Linux build: output discarded at the real-time rate)";
#endif

struct dm_audio_component { int kind; };
static struct dm_audio_component g_output = {1};
struct dm_audio_unit {
    pthread_mutex_t mu;                 // start / stop / properties
    AudioStreamBasicDescription in;     // the client's format (input scope)
    AURenderCallbackStruct cb;
    UInt32 frames;                      // frames per device callback (kAudioDevicePropertyBufferFrameSize)
    int initialized, running;
    Float64 sample_time;
    struct { AudioUnitPropertyID id; AudioUnitPropertyListenerProc proc; void *ud; } l[MAX_LISTENERS];
    int nl;
#ifdef __ANDROID__
    AAudioStream *stream;
    _Atomic int disconnected;
#else
    pthread_t clock;
    _Atomic int clock_run;
#endif
};

static AudioStreamBasicDescription device_format(void) {   // what the device takes: float stereo at 48 kHz (Core Audio's canonical output format)
    return (AudioStreamBasicDescription){.mSampleRate = DEVICE_RATE, .mFormatID = kAudioFormatLinearPCM, .mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked,
                                         .mBytesPerPacket = 4 * DEVICE_CHANNELS, .mFramesPerPacket = 1, .mBytesPerFrame = 4 * DEVICE_CHANNELS,
                                         .mChannelsPerFrame = DEVICE_CHANNELS, .mBitsPerChannel = 32};
}
static OSStatus render(AudioUnit u, void *data, UInt32 frames) {   // the client fills one device buffer
    AudioBufferList bl = {1, {{u->in.mChannelsPerFrame, frames * u->in.mBytesPerFrame, data}}};
    AudioUnitRenderActionFlags flags = 0;
    AudioTimeStamp ts = {.mSampleTime = u->sample_time, .mRateScalar = 1, .mFlags = 1};   // kAudioTimeStampSampleTimeValid
    u->sample_time += frames;
    return u->cb.inputProc ? u->cb.inputProc(u->cb.inputProcRefCon, &flags, &ts, 0, frames, &bl) : noErr;
}
#ifdef __ANDROID__
// ---- the device: an AAudio stream ----
static void tell_listeners(AudioUnit u, AudioUnitPropertyID id, AudioUnitScope scope) {
    pthread_mutex_lock(&u->mu);
    int n = u->nl; typeof(u->l[0]) l[MAX_LISTENERS]; memcpy(l, u->l, sizeof l);
    pthread_mutex_unlock(&u->mu);
    for (int i = 0; i < n; i++) if (l[i].id == id) l[i].proc(l[i].ud, u, id, scope, 0);
}

static aaudio_data_callback_result_t aa_data(AAudioStream *s, void *ud, void *data, int32_t frames) {
    (void)s;
    if (frames > 0) render(ud, data, (UInt32)frames);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}
static void *aa_disconnected_th(void *p) { tell_listeners(p, kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global); return NULL; }
static void aa_error(AAudioStream *s, void *ud, aaudio_result_t err) {   // on an AAudio thread, which must not close the stream: the listeners hear it from a helper thread
    (void)s; AudioUnit u = ud;
    NOTE("audio: the AAudio stream stopped (%s): the next start opens a new one", AAudio_convertResultToText(err));
    if (err == AAUDIO_ERROR_DISCONNECTED && !atomic_exchange(&u->disconnected, 1)) {
        pthread_t t; if (!pthread_create(&t, NULL, aa_disconnected_th, u)) pthread_detach(t);
    }
}
static void aa_close(AudioUnit u) { if (u->stream) { AAudioStream_close(u->stream); u->stream = NULL; } atomic_store(&u->disconnected, 0); }
static OSStatus aa_open(AudioUnit u) {
    AAudioStreamBuilder *b = NULL;
    aaudio_result_t r = AAudio_createStreamBuilder(&b);
    if (r != AAUDIO_OK) { NOTE("[RED] audio: AAudio_createStreamBuilder failed (%s)", AAudio_convertResultToText(r)); return kAudioUnitErr_FailedInitialization; }
    int fl = (u->in.mFormatFlags & kAudioFormatFlagIsFloat) != 0;
    AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setFormat(b, fl ? AAUDIO_FORMAT_PCM_FLOAT : AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setChannelCount(b, (int32_t)u->in.mChannelsPerFrame);
    AAudioStreamBuilder_setSampleRate(b, (int32_t)u->in.mSampleRate);
    AAudioStreamBuilder_setFramesPerDataCallback(b, (int32_t)u->frames);
    AAudioStreamBuilder_setDataCallback(b, aa_data, u);
    AAudioStreamBuilder_setErrorCallback(b, aa_error, u);
    r = AAudioStreamBuilder_openStream(b, &u->stream);
    AAudioStreamBuilder_delete(b);
    if (r != AAUDIO_OK) { u->stream = NULL; NOTE("[RED] audio: AAudio cannot open a %u-channel %s stream at %.0f Hz (%s)", u->in.mChannelsPerFrame, fl ? "float" : "16-bit",
                                                  u->in.mSampleRate, AAudio_convertResultToText(r)); return kAudioUnitErr_FormatNotSupported; }
    NOTE("audio: AAudio stream open: %d channels at %d Hz, %d frames a burst, %d a callback", AAudioStream_getChannelCount(u->stream), AAudioStream_getSampleRate(u->stream),
         AAudioStream_getFramesPerBurst(u->stream), AAudioStream_getFramesPerDataCallback(u->stream));
    return noErr;
}
static OSStatus device_start(AudioUnit u) {
    if (u->stream && (atomic_load(&u->disconnected) || AAudioStream_getState(u->stream) == AAUDIO_STREAM_STATE_DISCONNECTED)) aa_close(u);
    if (!u->stream) { OSStatus st = aa_open(u); if (st) return st; }
    aaudio_result_t r = AAudioStream_requestStart(u->stream);
    if (r != AAUDIO_OK) { NOTE("[RED] audio: AAudio stream start failed (%s)", AAudio_convertResultToText(r)); aa_close(u); return kAudioUnitErr_FailedInitialization; }
    return noErr;
}
static void device_stop(AudioUnit u) {
    if (!u->stream) return;
    if (AAudioStream_requestStop(u->stream) != AAUDIO_OK) { aa_close(u); return; }   // a stream that cannot stop (disconnected) is closed: no callback after this
    aaudio_stream_state_t st = AAudioStream_getState(u->stream);
    for (int i = 0; i < 20 && st != AAUDIO_STREAM_STATE_STOPPED && st != AAUDIO_STREAM_STATE_DISCONNECTED; i++)
        AAudioStream_waitForStateChange(u->stream, st, &st, 50 * 1000000ll);
    if (st != AAUDIO_STREAM_STATE_STOPPED) aa_close(u);   // still stopping after 1 s: closing it waits for its callback to return
}
static void device_dispose(AudioUnit u) { aa_close(u); }
#else
// ---- the device: a clock that discards ----
static void *clock_main(void *p) {
    AudioUnit u = p;
    pthread_setname_np("dm audio clock");   // Darwin's one-argument form (dm_linux_compat.h)
    size_t n = (size_t)u->frames * u->in.mBytesPerFrame; void *buf = malloc(n ? n : 1);
    if (!buf) abort();
    double rate = u->in.mSampleRate > 0 ? u->in.mSampleRate : DEVICE_RATE;
    uint64_t period = (uint64_t)(u->frames * 1e9 / rate + 0.5), k = 0;
    struct timespec t0; clock_gettime(CLOCK_MONOTONIC, &t0);
    while (atomic_load_explicit(&u->clock_run, memory_order_acquire)) {
        render(u, buf, u->frames);
        uint64_t due = (uint64_t)t0.tv_sec * 1000000000ull + (uint64_t)t0.tv_nsec + ++k * period;
        struct timespec ts = {(time_t)(due / 1000000000ull), (long)(due % 1000000000ull)};
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {}
    }
    free(buf);
    return NULL;
}
static OSStatus device_start(AudioUnit u) {
    RED_ONCE("audio: no sound device in the Linux build: the output AudioUnit pulls the game's PCM at the real-time rate and discards it");
    atomic_store_explicit(&u->clock_run, 1, memory_order_release);
    if (pthread_create(&u->clock, NULL, clock_main, u)) { atomic_store(&u->clock_run, 0); return kAudioUnitErr_FailedInitialization; }
    return noErr;
}
static void device_stop(AudioUnit u) { atomic_store_explicit(&u->clock_run, 0, memory_order_release); pthread_join(u->clock, NULL); }
static void device_dispose(AudioUnit u) { (void)u; }
#endif

// ---- AudioUnit ----
AudioComponent AudioComponentFindNext(AudioComponent inComponent, const AudioComponentDescription *d) {
    if (inComponent || !d || d->componentType != kAudioUnitType_Output) return NULL;   // one component: the output unit
    if (d->componentSubType != kAudioUnitSubType_DefaultOutput && d->componentSubType != kAudioUnitSubType_RemoteIO && d->componentSubType != kAudioUnitSubType_HALOutput) return NULL;
    return &g_output;
}
OSStatus AudioComponentInstanceNew(AudioComponent c, AudioComponentInstance *out) {
    if (c != &g_output || !out) return kAudioUnitErr_InvalidParameter;
    AudioUnit u = calloc(1, sizeof *u); if (!u) return kAudioUnitErr_FailedInitialization;
    pthread_mutex_init(&u->mu, NULL);
    u->in = device_format(); u->frames = 512;   // Core Audio's default device buffer
    *out = u; return noErr;
}
OSStatus AudioComponentInstanceDispose(AudioComponentInstance u) {
    if (!u) return kAudioUnitErr_InvalidParameter;
    if (u->running) AudioOutputUnitStop(u);
    device_dispose(u); pthread_mutex_destroy(&u->mu); free(u); return noErr;
}
OSStatus AudioUnitInitialize(AudioUnit u) { if (!u) return kAudioUnitErr_InvalidParameter; u->initialized = 1; return noErr; }
OSStatus AudioUnitUninitialize(AudioUnit u) { if (!u) return kAudioUnitErr_InvalidParameter; if (u->running) AudioOutputUnitStop(u); u->initialized = 0; return noErr; }
OSStatus AudioUnitGetProperty(AudioUnit u, AudioUnitPropertyID id, AudioUnitScope scope, AudioUnitElement el, void *out, UInt32 *size) {
    if (!u || !out || !size) return kAudioUnitErr_InvalidParameter;
    if (el) return kAudioUnitErr_InvalidElement;
    pthread_mutex_lock(&u->mu);
    OSStatus st = noErr;
    if (id == kAudioOutputUnitProperty_CurrentDevice && *size >= sizeof(AudioDeviceID)) { *(AudioDeviceID *)out = DEVICE_ID; *size = sizeof(AudioDeviceID); }
    else if (id == kAudioUnitProperty_StreamFormat && *size >= sizeof(AudioStreamBasicDescription)) {
        if (scope == kAudioUnitScope_Input) *(AudioStreamBasicDescription *)out = u->in;
        else if (scope == kAudioUnitScope_Output) {
            AudioStreamBasicDescription f = device_format();
#ifdef __ANDROID__
            if (u->stream) { f.mSampleRate = AAudioStream_getSampleRate(u->stream); f.mChannelsPerFrame = (UInt32)AAudioStream_getChannelCount(u->stream);
                             f.mBytesPerFrame = f.mBytesPerPacket = 4 * f.mChannelsPerFrame; }
#endif
            *(AudioStreamBasicDescription *)out = f;
        } else st = kAudioUnitErr_InvalidScope;
        if (!st) *size = sizeof(AudioStreamBasicDescription);
    } else if (id == kAudioDevicePropertyBufferFrameSize && *size >= sizeof(UInt32)) { *(UInt32 *)out = u->frames; *size = sizeof(UInt32); }
    else if (id == kAudioDevicePropertyBufferFrameSizeRange && *size >= sizeof(AudioValueRange)) { *(AudioValueRange *)out = (AudioValueRange){MIN_FRAMES, MAX_FRAMES}; *size = sizeof(AudioValueRange); }
    else st = kAudioUnitErr_InvalidProperty;
    pthread_mutex_unlock(&u->mu);
    return st;
}
static int pcm_ok(const AudioStreamBasicDescription *f) {   // interleaved packed linear PCM: 16-bit signed or 32-bit float, 1 to 8 channels
    if (f->mFormatID != kAudioFormatLinearPCM || (f->mFormatFlags & (kAudioFormatFlagIsNonInterleaved | kAudioFormatFlagIsBigEndian)) || !f->mChannelsPerFrame || f->mChannelsPerFrame > 8) return 0;
    if (!(f->mSampleRate >= 8000 && f->mSampleRate <= 192000)) return 0;
    if (f->mFormatFlags & kAudioFormatFlagIsFloat) return f->mBitsPerChannel == 32 && f->mBytesPerFrame == 4 * f->mChannelsPerFrame;
    return (f->mFormatFlags & kAudioFormatFlagIsSignedInteger) && f->mBitsPerChannel == 16 && f->mBytesPerFrame == 2 * f->mChannelsPerFrame;
}
OSStatus AudioUnitSetProperty(AudioUnit u, AudioUnitPropertyID id, AudioUnitScope scope, AudioUnitElement el, const void *in, UInt32 size) {
    if (!u || !in) return kAudioUnitErr_InvalidParameter;
    if (el) return kAudioUnitErr_InvalidElement;
    pthread_mutex_lock(&u->mu);
    OSStatus st = noErr;
    if (id == kAudioUnitProperty_StreamFormat) {
        if (scope != kAudioUnitScope_Input) st = kAudioUnitErr_PropertyNotWritable;   // the device's own format
        else if (size < sizeof(AudioStreamBasicDescription) || !pcm_ok(in)) st = kAudioUnitErr_FormatNotSupported;
        else if (u->running) st = kAudioUnitErr_PropertyNotWritable;
        else u->in = *(const AudioStreamBasicDescription *)in;
    } else if (id == kAudioUnitProperty_SetRenderCallback && size >= sizeof(AURenderCallbackStruct)) u->cb = *(const AURenderCallbackStruct *)in;
    else if (id == kAudioUnitProperty_AudioChannelLayout && scope == kAudioUnitScope_Input && size >= sizeof(AudioChannelLayout)) {
        // The client's channel order: Android's (and the silent clock's) channel masks order the channels of a 6-channel stream L R C LFE Ls Rs, which is MPEG_5_1_A; another
        // layout would need a remap this unit does not do
        const AudioChannelLayout *l = in;
        if (l->mChannelLayoutTag != kAudioChannelLayoutTag_MPEG_5_1_A && l->mChannelLayoutTag != kAudioChannelLayoutTag_Stereo) st = kAudioUnitErr_InvalidPropertyValue;
    } else if (id == kAudioDevicePropertyBufferFrameSize && size >= sizeof(UInt32)) {
        UInt32 f = *(const UInt32 *)in;
        if (f < MIN_FRAMES || f > MAX_FRAMES) st = kAudioUnitErr_InvalidPropertyValue;
        else u->frames = f;   // the next start's callback size
    } else if (id == kAudioOutputUnitProperty_EnableIO && size >= sizeof(UInt32)) {
        if (scope == kAudioUnitScope_Input && *(const UInt32 *)in) { RED_ONCE("audio: AudioUnit input (a microphone) is not implemented in the Linux build"); st = kAudioUnitErr_InvalidProperty; }
    } else st = kAudioUnitErr_InvalidProperty;
    pthread_mutex_unlock(&u->mu);
    return st;
}
OSStatus AudioUnitAddPropertyListener(AudioUnit u, AudioUnitPropertyID id, AudioUnitPropertyListenerProc proc, void *ud) {
    if (!u || !proc) return kAudioUnitErr_InvalidParameter;
    pthread_mutex_lock(&u->mu);
    OSStatus st = u->nl < MAX_LISTENERS ? noErr : kAudioUnitErr_FailedInitialization;
    if (!st) { u->l[u->nl].id = id; u->l[u->nl].proc = proc; u->l[u->nl].ud = ud; u->nl++; }
    pthread_mutex_unlock(&u->mu);
    return st;
}
OSStatus AudioUnitRemovePropertyListenerWithUserData(AudioUnit u, AudioUnitPropertyID id, AudioUnitPropertyListenerProc proc, void *ud) {
    if (!u) return kAudioUnitErr_InvalidParameter;
    pthread_mutex_lock(&u->mu);
    for (int i = 0; i < u->nl; i++) if (u->l[i].id == id && u->l[i].proc == proc && u->l[i].ud == ud) { u->l[i] = u->l[--u->nl]; i--; }
    pthread_mutex_unlock(&u->mu);
    return noErr;
}
OSStatus AudioUnitRender(AudioUnit u, AudioUnitRenderActionFlags *f, const AudioTimeStamp *ts, UInt32 bus, UInt32 frames, AudioBufferList *bl) {
    (void)u; (void)f; (void)ts; (void)bus; (void)frames; (void)bl;
    RED_ONCE("audio: AudioUnitRender (pulling an input unit) is not implemented in the Linux build");
    return kAudioUnitErr_InvalidProperty;
}
OSStatus AudioOutputUnitStart(AudioUnit u) {
    if (!u) return kAudioUnitErr_InvalidParameter;
    pthread_mutex_lock(&u->mu);
    OSStatus st = !u->initialized ? kAudioUnitErr_Uninitialized : u->running ? noErr : device_start(u);
    if (!st) u->running = 1;
    pthread_mutex_unlock(&u->mu);
    return st;
}
OSStatus AudioOutputUnitStop(AudioUnit u) {
    if (!u) return kAudioUnitErr_InvalidParameter;
    pthread_mutex_lock(&u->mu);
    if (u->running) { device_stop(u); u->running = 0; }
    pthread_mutex_unlock(&u->mu);
    return noErr;
}

// ---- the one output device ----
static OSStatus object_prop(AudioObjectID id, const AudioObjectPropertyAddress *a, UInt32 *size, void *out) {   // out NULL: the size only
    if (!a || !size) return kAudioHardwareIllegalOperationError;
    if (id == kAudioObjectSystemObject) {
        if (a->mSelector == kAudioHardwarePropertyDefaultOutputDevice || a->mSelector == kAudioHardwarePropertyDevices) {
            if (out) { if (*size < sizeof(AudioDeviceID)) return kAudioHardwareBadPropertySizeError; *(AudioDeviceID *)out = DEVICE_ID; }
            *size = sizeof(AudioDeviceID); return noErr;
        }
        if (a->mSelector == kAudioHardwarePropertyDefaultInputDevice) {   // no input device
            if (out) { if (*size < sizeof(AudioDeviceID)) return kAudioHardwareBadPropertySizeError; *(AudioDeviceID *)out = kAudioObjectUnknown; }
            *size = sizeof(AudioDeviceID); return noErr;
        }
        return kAudioHardwareUnknownPropertyError;
    }
    if (id != DEVICE_ID) return kAudioHardwareBadObjectError;
    if (a->mSelector == kAudioObjectPropertyName) {
        if (out) { if (*size < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError; *(CFStringRef *)out = dm_cf_string_literal(k_device_name); }
        *size = sizeof(CFStringRef); return noErr;
    }
    if (a->mSelector == kAudioDevicePropertyStreamFormat && a->mScope != kAudioObjectPropertyScopeInput) {
        if (out) { if (*size < sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError; *(AudioStreamBasicDescription *)out = device_format(); }
        *size = sizeof(AudioStreamBasicDescription); return noErr;
    }
    if (a->mSelector == kAudioDevicePropertyNominalSampleRate) {
        if (out) { if (*size < sizeof(Float64)) return kAudioHardwareBadPropertySizeError; *(Float64 *)out = DEVICE_RATE; }
        *size = sizeof(Float64); return noErr;
    }
    return kAudioHardwareUnknownPropertyError;   // the preferred channel layout among them: this device has none (stereo)
}
OSStatus AudioObjectGetPropertyDataSize(AudioObjectID id, const AudioObjectPropertyAddress *a, UInt32 qs, const void *q, UInt32 *size) { (void)qs; (void)q; return object_prop(id, a, size, NULL); }
OSStatus AudioObjectGetPropertyData(AudioObjectID id, const AudioObjectPropertyAddress *a, UInt32 qs, const void *q, UInt32 *size, void *out) {
    (void)qs; (void)q; if (!out) return kAudioHardwareIllegalOperationError;
    return object_prop(id, a, size, out);
}
OSStatus AudioObjectSetPropertyData(AudioObjectID id, const AudioObjectPropertyAddress *a, UInt32 qs, const void *q, UInt32 size, const void *in) {
    (void)id; (void)a; (void)qs; (void)q; (void)size; (void)in;
    RED_ONCE("audio: AudioObjectSetPropertyData is not implemented in the Linux build (the one output device has nothing to set)");
    return kAudioHardwareUnsupportedOperationError;
}
// The device never changes, so its listeners are never called (an Android route change reaches the AudioUnit's CurrentDevice listeners instead)
OSStatus AudioObjectAddPropertyListener(AudioObjectID id, const AudioObjectPropertyAddress *a, AudioObjectPropertyListenerProc p, void *ud) {
    (void)a; (void)p; (void)ud; return id == kAudioObjectSystemObject || id == DEVICE_ID ? noErr : kAudioHardwareBadObjectError;
}
OSStatus AudioObjectRemovePropertyListener(AudioObjectID id, const AudioObjectPropertyAddress *a, AudioObjectPropertyListenerProc p, void *ud) {
    (void)a; (void)p; (void)ud; return id == kAudioObjectSystemObject || id == DEVICE_ID ? noErr : kAudioHardwareBadObjectError;
}

// ---- kAudioFormatProperty_ChannelMap ----
// A layout's channel labels in order: by tag (those this header names), by bitmap (bit k is label k + 1) or by descriptions. 0 when the layout cannot be read
static int layout_labels(const AudioChannelLayout *l, AudioChannelLabel *out, int cap) {
    static const AudioChannelLabel mono[] = {kAudioChannelLabel_Center}, stereo[] = {kAudioChannelLabel_Left, kAudioChannelLabel_Right},
        m50a[] = {kAudioChannelLabel_Left, kAudioChannelLabel_Right, kAudioChannelLabel_Center, kAudioChannelLabel_LeftSurround, kAudioChannelLabel_RightSurround},
        m51a[] = {kAudioChannelLabel_Left, kAudioChannelLabel_Right, kAudioChannelLabel_Center, kAudioChannelLabel_LFEScreen, kAudioChannelLabel_LeftSurround, kAudioChannelLabel_RightSurround};
    const AudioChannelLabel *t = NULL; int n = 0;
    switch (l->mChannelLayoutTag) {
        case kAudioChannelLayoutTag_UseChannelDescriptions:
            n = (int)l->mNumberChannelDescriptions; if (n > cap) n = cap;
            for (int i = 0; i < n; i++) out[i] = l->mChannelDescriptions[i].mChannelLabel;
            return n;
        case kAudioChannelLayoutTag_UseChannelBitmap:
            for (int b = 0; b < 32 && n < cap; b++) if (l->mChannelBitmap & (1u << b)) out[n++] = (AudioChannelLabel)(b + 1);
            return n;
        case kAudioChannelLayoutTag_Mono: t = mono; n = 1; break;
        case kAudioChannelLayoutTag_Stereo: t = stereo; n = 2; break;
        case kAudioChannelLayoutTag_MPEG_5_0_A: t = m50a; n = 5; break;
        case kAudioChannelLayoutTag_MPEG_5_1_A: t = m51a; n = 6; break;
        default:
            if ((l->mChannelLayoutTag >> 16) == (kAudioChannelLayoutTag_DiscreteInOrder >> 16)) {   // discrete channels: labels no other layout's channel has
                n = (int)AudioChannelLayoutTag_GetNumberOfChannels(l->mChannelLayoutTag); if (n > cap) n = cap;
                for (int i = 0; i < n; i++) out[i] = kAudioChannelLabel_Discrete_0 + (AudioChannelLabel)i;
                return n;
            }
            RED_ONCE("audio: channel layout tag %#x is not known to the Linux build's ChannelMap", l->mChannelLayoutTag);
            return 0;
    }
    if (n > cap) n = cap;
    memcpy(out, t, (size_t)n * sizeof *out);
    return n;
}
static OSStatus channel_map(UInt32 spec_size, const void *spec, SInt32 *map, UInt32 *size) {
    if (spec_size < 2 * sizeof(void *) || !spec || !size) return kAudioFormatUnsupportedPropertyError;
    const AudioChannelLayout *const *pair = spec;
    AudioChannelLabel a[64], b[64];
    int na = layout_labels(pair[0], a, 64), nb = layout_labels(pair[1], b, 64);
    if (!na || !nb) return kAudioFormatUnknownFormatError;
    if (map) {
        if (*size < (UInt32)nb * sizeof(SInt32)) return kAudioFormatUnsupportedPropertyError;
        // Core Audio's surround fallback: a device with rear speakers and no side pair (neither Left/Right Surround nor the Direct
        // pair) takes the source's surround pair on its rear pair; any other device keeps exact labels only, so a mixed or 7.1 back stays unmapped
        int has[4] = {0};
        for (int j = 0; j < nb; j++) {
            if (b[j] == kAudioChannelLabel_LeftSurround || b[j] == kAudioChannelLabel_RightSurround) has[0] = 1;
            if (b[j] == kAudioChannelLabel_LeftSurroundDirect || b[j] == kAudioChannelLabel_RightSurroundDirect) has[1] = 1;
            if (b[j] == kAudioChannelLabel_RearSurroundLeft) has[2] = 1;
            if (b[j] == kAudioChannelLabel_RearSurroundRight) has[3] = 1;
        }
        int rear_as_side = !has[0] && !has[1] && has[2] && has[3];
        for (int j = 0; j < nb; j++) {
            AudioChannelLabel want = b[j];
            if (rear_as_side && want == kAudioChannelLabel_RearSurroundLeft) want = kAudioChannelLabel_LeftSurround;
            if (rear_as_side && want == kAudioChannelLabel_RearSurroundRight) want = kAudioChannelLabel_RightSurround;
            map[j] = -1;
            if (want == kAudioChannelLabel_Unknown || want == kAudioChannelLabel_Unused) continue;
            for (int i = 0; i < na; i++) if (a[i] == want) { map[j] = i; break; }
            if (map[j] < 0 && want != b[j]) for (int i = 0; i < na; i++) if (a[i] == b[j]) { map[j] = i; break; }
        }
    }
    *size = (UInt32)nb * sizeof(SInt32);
    return noErr;
}
OSStatus AudioFormatGetPropertyInfo(AudioFormatPropertyID id, UInt32 spec_size, const void *spec, UInt32 *size) {
    if (id != kAudioFormatProperty_ChannelMap) { RED_ONCE("audio: AudioFormat property %#x is not implemented in the Linux build", id); return kAudioFormatUnsupportedPropertyError; }
    return channel_map(spec_size, spec, NULL, size);
}
OSStatus AudioFormatGetProperty(AudioFormatPropertyID id, UInt32 spec_size, const void *spec, UInt32 *size, void *out) {
    if (id != kAudioFormatProperty_ChannelMap) { RED_ONCE("audio: AudioFormat property %#x is not implemented in the Linux build", id); return kAudioFormatUnsupportedPropertyError; }
    return out ? channel_map(spec_size, spec, out, size) : kAudioFormatUnsupportedPropertyError;
}

// ---- AudioConverter: weak stand-ins ----
// The AAC decoder is linux/aac_linux.c (on dm/third_party/fdk-aac), whose definitions replace these where a program links it: the host does, and t_aac_linux. Every other program
// that cc.sh links gets these, and no converter is ever made
#define DM_WEAK __attribute__((weak))
DM_WEAK OSStatus AudioConverterNew(const AudioStreamBasicDescription *from, const AudioStreamBasicDescription *to, AudioConverterRef *out) {
    (void)to; if (out) *out = NULL;
    RED_ONCE("audio: no AudioConverter in this program (format %#x asked): the AAC decoder, linux/aac_linux.c, is not linked into it", from ? from->mFormatID : 0);
    return kAudioConverterErr_FormatNotSupported;
}
DM_WEAK OSStatus AudioConverterDispose(AudioConverterRef c) { return c ? kAudioConverterErr_FormatNotSupported : noErr; }   // none is ever made
DM_WEAK OSStatus AudioConverterReset(AudioConverterRef c) { (void)c; return kAudioConverterErr_FormatNotSupported; }
DM_WEAK OSStatus AudioConverterSetProperty(AudioConverterRef c, AudioConverterPropertyID id, UInt32 n, const void *p) { (void)c; (void)id; (void)n; (void)p; return kAudioConverterErr_FormatNotSupported; }
DM_WEAK OSStatus AudioConverterFillComplexBuffer(AudioConverterRef c, AudioConverterComplexInputDataProc proc, void *ud, UInt32 *n, AudioBufferList *out, AudioStreamPacketDescription *pd) {
    (void)c; (void)proc; (void)ud; (void)out; (void)pd; if (n) *n = 0; return kAudioConverterErr_FormatNotSupported;
}
