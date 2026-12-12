// Linux / Android compat (dm/host/linux): VideoToolbox is absent. This header declares, with Apple's names, the subset of VideoToolbox / CoreMedia / CoreVideo (and the
// CoreFoundation containers they take) that hle_movie_vt.h, hle_movie_av1.c and hle_movie_avc.c use, so those files build unchanged, and makes every decoder unavailable:
//   - VTIsHardwareDecodeSupported is false: hle_movie_av1.c decodes AV1 with dav1d from the first packet (as on a Mac without hardware AV1)
//   - every creation (format description, block and sample buffer, session, pixel buffer, CF data / dictionary / number) fails with a [RED] line, once each: no object of these
//     types ever exists here, so the remaining functions only ever see NULL and answer as for nothing (0, NULL, an error)
//   - on glibc that leaves H.264 movies black with hle_movie_avc.c's own [RED] line ("parameter sets give no format description"); Android builds replace hle_movie_avc.c with
//     linux/movie_avc_android.c, a decoder on AMediaCodec behind the same interface (hle_movie_avc.h)
#pragma once
#ifdef __APPLE__
#error "dm/host/linux/include is for Linux and Android builds only"
#endif
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <CoreFoundation/CoreFoundation.h>

typedef int32_t OSStatus;
typedef uint32_t UInt32, OSType, FourCharCode;
typedef int32_t SInt32;
typedef int64_t SInt64;
#ifndef noErr
#define noErr 0
#endif
#define DM_VT_ABSENT(what) do { static _Atomic int once_; if (!atomic_exchange(&once_, 1)) { flockfile(stderr); \
    fprintf(stderr, "[dm] [RED] movie: %s: there is no VideoToolbox in the Linux build\n", what); funlockfile(stderr); } } while (0)

// ---- CoreFoundation containers: never made here ----
typedef const struct __CFAllocator *CFAllocatorRef;
typedef const struct dm_cf_data *CFDataRef;
typedef const struct dm_cf_dictionary *CFDictionaryRef;
typedef const struct dm_cf_number *CFNumberRef;
typedef struct { CFIndex version; const void *retain, *release, *copyDescription, *equal, *hash; } CFDictionaryKeyCallBacks;
typedef struct { CFIndex version; const void *retain, *release, *copyDescription, *equal; } CFDictionaryValueCallBacks;
static const CFDictionaryKeyCallBacks kCFTypeDictionaryKeyCallBacks;
static const CFDictionaryValueCallBacks kCFTypeDictionaryValueCallBacks;
typedef CFIndex CFNumberType;
#define kCFNumberSInt32Type 3
static inline CFDataRef CFDataCreate(CFAllocatorRef a, const UInt8 *bytes, CFIndex n) { (void)a; (void)bytes; (void)n; DM_VT_ABSENT("CFDataCreate"); return NULL; }
static inline CFDictionaryRef CFDictionaryCreate(CFAllocatorRef a, const void **k, const void **v, CFIndex n, const CFDictionaryKeyCallBacks *kc, const CFDictionaryValueCallBacks *vc) {
    (void)a; (void)k; (void)v; (void)n; (void)kc; (void)vc; DM_VT_ABSENT("CFDictionaryCreate"); return NULL;
}
static inline CFNumberRef CFNumberCreate(CFAllocatorRef a, CFNumberType t, const void *v) { (void)a; (void)t; (void)v; DM_VT_ABSENT("CFNumberCreate"); return NULL; }

// ---- CoreMedia ----
typedef SInt64 CMTimeValue;
typedef int32_t CMTimeScale;
typedef struct { CMTimeValue value; CMTimeScale timescale; uint32_t flags; int64_t epoch; } CMTime;
typedef struct { CMTime duration, presentationTimeStamp, decodeTimeStamp; } CMSampleTimingInfo;
typedef struct { int32_t width, height; } CMVideoDimensions;
typedef const struct dm_cm_format *CMFormatDescriptionRef, *CMVideoFormatDescriptionRef;
typedef struct dm_cm_block *CMBlockBufferRef;
typedef struct dm_cm_sample *CMSampleBufferRef;
typedef uint32_t CMBlockBufferFlags, CMVideoCodecType;
static const CMTime kCMTimeInvalid = {0, 0, 0, 0};
static inline CMTime CMTimeMake(int64_t value, int32_t timescale) { return (CMTime){value, timescale, 1, 0}; }   // kCMTimeFlags_Valid
#define kCMVideoCodecType_H264 0x61766331u   // 'avc1'
#define kCMVideoCodecType_AV1 0x61763031u    // 'av01'
#define kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms CFSTR("SampleDescriptionExtensionAtoms")
#define kCMFormatDescriptionExtension_YCbCrMatrix CFSTR("YCbCrMatrix")
#define kCMFormatDescriptionYCbCrMatrix_ITU_R_709_2 CFSTR("ITU_R_709_2")
#define kCMBlockBufferNoErr 0
#define kCMFormatDescriptionError_InvalidParameter (-12710)
#define kCMBlockBufferStructureAllocationFailedErr (-12700)
#define kCMSampleBufferError_AllocationFailed (-12730)
static inline OSStatus CMVideoFormatDescriptionCreate(CFAllocatorRef a, CMVideoCodecType c, int32_t w, int32_t h, CFDictionaryRef ext, CMVideoFormatDescriptionRef *out) {
    (void)a; (void)c; (void)w; (void)h; (void)ext; if (out) *out = NULL; DM_VT_ABSENT("CMVideoFormatDescriptionCreate"); return kCMFormatDescriptionError_InvalidParameter;
}
static inline OSStatus CMVideoFormatDescriptionCreateFromH264ParameterSets(CFAllocatorRef a, size_t n, const uint8_t *const *ps, const size_t *sz, int nal_len, CMFormatDescriptionRef *out) {
    (void)a; (void)n; (void)ps; (void)sz; (void)nal_len; if (out) *out = NULL; DM_VT_ABSENT("CMVideoFormatDescriptionCreateFromH264ParameterSets"); return kCMFormatDescriptionError_InvalidParameter;
}
static inline CMVideoDimensions CMVideoFormatDescriptionGetDimensions(CMVideoFormatDescriptionRef f) { (void)f; return (CMVideoDimensions){0, 0}; }
static inline CFTypeRef CMFormatDescriptionGetExtension(CMFormatDescriptionRef f, CFStringRef key) { (void)f; (void)key; return NULL; }
static inline OSStatus CMBlockBufferCreateWithMemoryBlock(CFAllocatorRef a, void *mem, size_t n, CFAllocatorRef ba, const void *custom, size_t off, size_t len, CMBlockBufferFlags fl, CMBlockBufferRef *out) {
    (void)a; (void)mem; (void)n; (void)ba; (void)custom; (void)off; (void)len; (void)fl; if (out) *out = NULL; DM_VT_ABSENT("CMBlockBufferCreateWithMemoryBlock"); return kCMBlockBufferStructureAllocationFailedErr;
}
static inline OSStatus CMBlockBufferReplaceDataBytes(const void *src, CMBlockBufferRef b, size_t off, size_t n) { (void)src; (void)b; (void)off; (void)n; return kCMBlockBufferStructureAllocationFailedErr; }
static inline size_t CMBlockBufferGetDataLength(CMBlockBufferRef b) { (void)b; return 0; }
static inline OSStatus CMBlockBufferCopyDataBytes(CMBlockBufferRef b, size_t off, size_t n, void *dst) { (void)b; (void)off; (void)n; (void)dst; return kCMBlockBufferStructureAllocationFailedErr; }
static inline OSStatus CMSampleBufferCreateReady(CFAllocatorRef a, CMBlockBufferRef b, CMFormatDescriptionRef f, long ns, long nt, const CMSampleTimingInfo *t, long nz, const size_t *sz, CMSampleBufferRef *out) {
    (void)a; (void)b; (void)f; (void)ns; (void)nt; (void)t; (void)nz; (void)sz; if (out) *out = NULL; DM_VT_ABSENT("CMSampleBufferCreateReady"); return kCMSampleBufferError_AllocationFailed;
}
static inline CMBlockBufferRef CMSampleBufferGetDataBuffer(CMSampleBufferRef s) { (void)s; return NULL; }
static inline CMTime CMSampleBufferGetPresentationTimeStamp(CMSampleBufferRef s) { (void)s; return kCMTimeInvalid; }

// ---- CoreVideo ----
typedef struct dm_cv_buffer *CVBufferRef, *CVImageBufferRef, *CVPixelBufferRef;
typedef int32_t CVReturn;
typedef uint64_t CVPixelBufferLockFlags;
#define kCVReturnSuccess 0
#define kCVReturnError (-6660)
#define kCVPixelBufferLock_ReadOnly 1ull
#define kCVPixelFormatType_32BGRA 0x42475241u                          // 'BGRA'
#define kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange 0x34323076u    // '420v'
#define kCVPixelBufferPixelFormatTypeKey CFSTR("PixelFormatType")
#define kCVImageBufferYCbCrMatrixKey CFSTR("YCbCrMatrix")
#define kCVImageBufferYCbCrMatrix_ITU_R_709_2 CFSTR("ITU_R_709_2")
#define kCVImageBufferYCbCrMatrix_ITU_R_2020 CFSTR("ITU_R_2020")
static inline CVReturn CVPixelBufferCreate(CFAllocatorRef a, size_t w, size_t h, OSType f, CFDictionaryRef attrs, CVPixelBufferRef *out) {
    (void)a; (void)w; (void)h; (void)f; (void)attrs; if (out) *out = NULL; DM_VT_ABSENT("CVPixelBufferCreate"); return kCVReturnError;
}
static inline CVPixelBufferRef CVPixelBufferRetain(CVPixelBufferRef b) { return b; }
static inline void CVPixelBufferRelease(CVPixelBufferRef b) { (void)b; }
static inline CVReturn CVPixelBufferLockBaseAddress(CVPixelBufferRef b, CVPixelBufferLockFlags f) { (void)f; return b ? kCVReturnSuccess : kCVReturnError; }
static inline CVReturn CVPixelBufferUnlockBaseAddress(CVPixelBufferRef b, CVPixelBufferLockFlags f) { (void)f; return b ? kCVReturnSuccess : kCVReturnError; }
static inline size_t CVPixelBufferGetWidth(CVPixelBufferRef b) { (void)b; return 0; }
static inline size_t CVPixelBufferGetHeight(CVPixelBufferRef b) { (void)b; return 0; }
static inline size_t CVPixelBufferGetBytesPerRow(CVPixelBufferRef b) { (void)b; return 0; }
static inline void *CVPixelBufferGetBaseAddress(CVPixelBufferRef b) { (void)b; return NULL; }
static inline size_t CVPixelBufferGetWidthOfPlane(CVPixelBufferRef b, size_t p) { (void)b; (void)p; return 0; }
static inline size_t CVPixelBufferGetHeightOfPlane(CVPixelBufferRef b, size_t p) { (void)b; (void)p; return 0; }
static inline size_t CVPixelBufferGetBytesPerRowOfPlane(CVPixelBufferRef b, size_t p) { (void)b; (void)p; return 0; }
static inline void *CVPixelBufferGetBaseAddressOfPlane(CVPixelBufferRef b, size_t p) { (void)b; (void)p; return NULL; }
typedef uint32_t CVAttachmentMode;
static inline CFTypeRef CVBufferCopyAttachment(CVBufferRef b, CFStringRef key, CVAttachmentMode *mode) { (void)b; (void)key; (void)mode; return NULL; }

// ---- VideoToolbox ----
typedef struct dm_vt_session *VTDecompressionSessionRef;
typedef uint32_t VTDecodeFrameFlags, VTDecodeInfoFlags;
typedef void (*VTDecompressionOutputCallback)(void *decompressionOutputRefCon, void *sourceFrameRefCon, OSStatus status, VTDecodeInfoFlags infoFlags, CVImageBufferRef imageBuffer,
                                              CMTime presentationTimeStamp, CMTime presentationDuration);
typedef struct { VTDecompressionOutputCallback decompressionOutputCallback; void *decompressionOutputRefCon; } VTDecompressionOutputCallbackRecord;
#define kVTDecodeFrame_DoNotOutputFrame (1u << 1)
#define kVTInvalidSessionErr (-12903)
#define kVTVideoDecoderNotAvailableNowErr (-12913)
#define kVTCouldNotFindVideoDecoderErr (-12906)
static inline Boolean VTIsHardwareDecodeSupported(CMVideoCodecType c) { (void)c; return 0; }
static inline OSStatus VTDecompressionSessionCreate(CFAllocatorRef a, CMVideoFormatDescriptionRef f, CFDictionaryRef spec, CFDictionaryRef attrs, const VTDecompressionOutputCallbackRecord *cb,
                                                    VTDecompressionSessionRef *out) {
    (void)a; (void)f; (void)spec; (void)attrs; (void)cb; if (out) *out = NULL; DM_VT_ABSENT("VTDecompressionSessionCreate"); return kVTCouldNotFindVideoDecoderErr;
}
static inline OSStatus VTDecompressionSessionDecodeFrame(VTDecompressionSessionRef s, CMSampleBufferRef b, VTDecodeFrameFlags f, void *src, VTDecodeInfoFlags *info) {
    (void)s; (void)b; (void)f; (void)src; if (info) *info = 0; return kVTInvalidSessionErr;
}
static inline OSStatus VTDecompressionSessionWaitForAsynchronousFrames(VTDecompressionSessionRef s) { (void)s; return kVTInvalidSessionErr; }
static inline void VTDecompressionSessionInvalidate(VTDecompressionSessionRef s) { (void)s; }
