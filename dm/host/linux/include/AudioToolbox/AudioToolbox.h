// Linux / Android compat (dm/host/linux): the subset of AudioToolbox / Core Audio that hle_audio.c (AudioOut, OutputStream and the host DeviceSink outputs) and hle_movie.c
// (AAC) call, with Apple's names, values and signatures, so those files build unchanged. Implemented in linux/audiotoolbox.c:
//   - one output AudioUnit kind: kAudioUnitType_Output with the DefaultOutput / RemoteIO / HALOutput subtypes. It takes the client's interleaved PCM format on its input scope and
//     pulls the render callback from the device's thread: on Android an AAudio stream (API 26+; low-latency, shared), elsewhere a silent clock that pulls at the real-time rate
//     and discards what it gets (there is no sound device in the Linux build), with a [RED] line when one starts
//   - one output device (kAudioObjectSystemObject's default output and its only device): its name, a stereo 48 kHz stream format, no preferred channel layout
//   - kAudioFormatProperty_ChannelMap for layouts given by tag, bitmap or descriptions (the tags listed below)
//   - AudioConverter: the AAC decoder hle_movie.c asks for (AAC-LC, HE-AAC v1 / v2; raw access units with an MPEG-4 ES descriptor or AudioSpecificConfig as the magic cookie, to
//     interleaved 16-bit PCM), on the Fraunhofer FDK decoder (dm/third_party/fdk-aac) in linux/aac_linux.c, which the host and the AAC test link. Every other conversion, and
//     a program that does not link aac_linux.c, gets linux/audiotoolbox.c's weak stand-ins: AudioConverterNew fails (kAudioConverterErr_FormatNotSupported) with a [RED] line
// Listeners are kept and called for nothing: this device never changes.
#pragma once
#ifdef __APPLE__
#error "dm/host/linux/include is for Linux and Android builds only"
#endif
#include <stdbool.h>   // Apple's framework headers bring it (CoreFoundation's), and hle_audio.c uses bool
#include <stdint.h>
#include <CoreFoundation/CoreFoundation.h>

typedef int32_t OSStatus;
typedef uint32_t UInt32, OSType, FourCharCode;
typedef int32_t SInt32;
typedef uint64_t UInt64;
typedef int64_t SInt64;
typedef uint16_t UInt16;
typedef double Float64;
typedef float Float32;
typedef const struct __CFAllocator *CFAllocatorRef;
#ifndef noErr
#define noErr 0
#endif

// ---- Core Audio: objects, devices, formats ----
typedef UInt32 AudioObjectID, AudioDeviceID, AudioObjectPropertySelector, AudioObjectPropertyScope, AudioObjectPropertyElement;
typedef struct { AudioObjectPropertySelector mSelector; AudioObjectPropertyScope mScope; AudioObjectPropertyElement mElement; } AudioObjectPropertyAddress;
typedef OSStatus (*AudioObjectPropertyListenerProc)(AudioObjectID inObjectID, UInt32 inNumberAddresses, const AudioObjectPropertyAddress *inAddresses, void *inClientData);
#define kAudioObjectUnknown 0u
#define kAudioObjectSystemObject 1u
#define kAudioObjectPropertyScopeGlobal 0x676c6f62u           // 'glob'
#define kAudioObjectPropertyScopeInput 0x696e7074u            // 'inpt'
#define kAudioObjectPropertyScopeOutput 0x6f757470u           // 'outp'
#define kAudioObjectPropertyElementMain 0u
#define kAudioObjectPropertyName 0x6c6e616du                  // 'lnam'
#define kAudioHardwarePropertyDevices 0x64657623u             // 'dev#'
#define kAudioHardwarePropertyDefaultOutputDevice 0x644f7574u // 'dOut'
#define kAudioHardwarePropertyDefaultInputDevice 0x64496e20u  // 'dIn '
#define kAudioDevicePropertyStreamFormat 0x73666d74u          // 'sfmt'
#define kAudioDevicePropertyPreferredChannelLayout 0x73726e64u   // 'srnd'
#define kAudioDevicePropertyBufferFrameSize 0x6673697au       // 'fsiz'
#define kAudioDevicePropertyBufferFrameSizeRange 0x66737a23u  // 'fsz#'
#define kAudioDevicePropertyNominalSampleRate 0x6e737274u     // 'nsrt'
#define kAudioHardwareNoError 0
#define kAudioHardwareUnknownPropertyError 0x77686f3f         // 'who?'
#define kAudioHardwareBadPropertySizeError 0x2173697a         // '!siz'
#define kAudioHardwareBadObjectError 0x216f626a               // '!obj'
#define kAudioHardwareIllegalOperationError 0x6e6f7065        // 'nope'
#define kAudioHardwareUnsupportedOperationError 0x756e6f70    // 'unop'
OSStatus AudioObjectGetPropertyDataSize(AudioObjectID inObjectID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 *outDataSize);
OSStatus AudioObjectGetPropertyData(AudioObjectID inObjectID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 *ioDataSize, void *outData);
OSStatus AudioObjectSetPropertyData(AudioObjectID inObjectID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 inDataSize, const void *inData);
OSStatus AudioObjectAddPropertyListener(AudioObjectID inObjectID, const AudioObjectPropertyAddress *inAddress, AudioObjectPropertyListenerProc inListener, void *inClientData);
OSStatus AudioObjectRemovePropertyListener(AudioObjectID inObjectID, const AudioObjectPropertyAddress *inAddress, AudioObjectPropertyListenerProc inListener, void *inClientData);

typedef struct { Float64 mSampleRate; UInt32 mFormatID, mFormatFlags, mBytesPerPacket, mFramesPerPacket, mBytesPerFrame, mChannelsPerFrame, mBitsPerChannel, mReserved; } AudioStreamBasicDescription;
typedef struct { SInt64 mStartOffset; UInt32 mVariableFramesInPacket, mDataByteSize; } AudioStreamPacketDescription;
typedef struct { Float64 mMinimum, mMaximum; } AudioValueRange;
#define kAudioFormatLinearPCM 0x6c70636du   // 'lpcm'
#define kAudioFormatMPEG4AAC 0x61616320u    // 'aac '
#define kAudioFormatFlagIsFloat (1u << 0)
#define kAudioFormatFlagIsBigEndian (1u << 1)
#define kAudioFormatFlagIsSignedInteger (1u << 2)
#define kAudioFormatFlagIsPacked (1u << 3)
#define kAudioFormatFlagIsNonInterleaved (1u << 5)
#define kLinearPCMFormatFlagIsFloat kAudioFormatFlagIsFloat
#define kLinearPCMFormatFlagIsBigEndian kAudioFormatFlagIsBigEndian
#define kLinearPCMFormatFlagIsSignedInteger kAudioFormatFlagIsSignedInteger
#define kLinearPCMFormatFlagIsPacked kAudioFormatFlagIsPacked
#define kLinearPCMFormatFlagIsNonInterleaved kAudioFormatFlagIsNonInterleaved

// ---- channel layouts (CoreAudioBaseTypes.h values) ----
typedef UInt32 AudioChannelLayoutTag, AudioChannelLabel, AudioChannelBitmap, AudioChannelFlags;
typedef struct { AudioChannelLabel mChannelLabel; AudioChannelFlags mChannelFlags; Float32 mCoordinates[3]; } AudioChannelDescription;
typedef struct { AudioChannelLayoutTag mChannelLayoutTag; AudioChannelBitmap mChannelBitmap; UInt32 mNumberChannelDescriptions; AudioChannelDescription mChannelDescriptions[1]; } AudioChannelLayout;
#define kAudioChannelLabel_Unknown 0xFFFFFFFFu
#define kAudioChannelLabel_Unused 0u
#define kAudioChannelLabel_Left 1u
#define kAudioChannelLabel_Right 2u
#define kAudioChannelLabel_Center 3u
#define kAudioChannelLabel_LFEScreen 4u
#define kAudioChannelLabel_LeftSurround 5u
#define kAudioChannelLabel_RightSurround 6u
#define kAudioChannelLabel_CenterSurround 9u
#define kAudioChannelLabel_LeftSurroundDirect 10u
#define kAudioChannelLabel_RightSurroundDirect 11u
#define kAudioChannelLabel_RearSurroundLeft 33u
#define kAudioChannelLabel_RearSurroundRight 34u
#define kAudioChannelLabel_Discrete_0 ((1u << 16) | 0)
#define kAudioChannelBit_Left (1u << 0)
#define kAudioChannelBit_Right (1u << 1)
#define kAudioChannelBit_Center (1u << 2)
#define kAudioChannelBit_LFEScreen (1u << 3)
#define kAudioChannelBit_LeftSurround (1u << 4)
#define kAudioChannelBit_RightSurround (1u << 5)
#define kAudioChannelLayoutTag_UseChannelDescriptions ((0u << 16) | 0)
#define kAudioChannelLayoutTag_UseChannelBitmap ((1u << 16) | 0)
#define kAudioChannelLayoutTag_Mono ((100u << 16) | 1)
#define kAudioChannelLayoutTag_Stereo ((101u << 16) | 2)
#define kAudioChannelLayoutTag_MPEG_5_0_A ((117u << 16) | 5)
#define kAudioChannelLayoutTag_MPEG_5_1_A ((121u << 16) | 6)
#define kAudioChannelLayoutTag_DiscreteInOrder ((147u << 16) | 0)
#define kAudioChannelLayoutTag_DTS_6_1_B ((171u << 16) | 7)
#define AudioChannelLayoutTag_GetNumberOfChannels(tag) ((UInt32)((tag) & 0x0000FFFF))
typedef UInt32 AudioFormatPropertyID;
#define kAudioFormatProperty_ChannelMap 0x63686d70u   // 'chmp': for each channel of the second layout, the index of the first layout's channel with its label, or -1
#define kAudioFormatUnsupportedPropertyError 0x70726f70   // 'prop'
#define kAudioFormatUnknownFormatError 0x21666d74         // '!fmt'
OSStatus AudioFormatGetPropertyInfo(AudioFormatPropertyID inPropertyID, UInt32 inSpecifierSize, const void *inSpecifier, UInt32 *outPropertyDataSize);
OSStatus AudioFormatGetProperty(AudioFormatPropertyID inPropertyID, UInt32 inSpecifierSize, const void *inSpecifier, UInt32 *ioPropertyDataSize, void *outPropertyData);

// ---- AudioUnit (output units only) ----
typedef struct dm_audio_component *AudioComponent;
typedef struct dm_audio_unit *AudioComponentInstance;
typedef AudioComponentInstance AudioUnit;
typedef struct { OSType componentType, componentSubType, componentManufacturer; UInt32 componentFlags, componentFlagsMask; } AudioComponentDescription;
typedef UInt32 AudioUnitPropertyID, AudioUnitScope, AudioUnitElement, AudioUnitRenderActionFlags;
typedef struct { Float64 mSampleTime; UInt64 mHostTime; Float64 mRateScalar; UInt64 mWordClockTime; UInt32 mFlags, mReserved; } AudioTimeStamp;
typedef struct { UInt32 mNumberChannels, mDataByteSize; void *mData; } AudioBuffer;
typedef struct { UInt32 mNumberBuffers; AudioBuffer mBuffers[1]; } AudioBufferList;
typedef OSStatus (*AURenderCallback)(void *inRefCon, AudioUnitRenderActionFlags *ioActionFlags, const AudioTimeStamp *inTimeStamp, UInt32 inBusNumber, UInt32 inNumberFrames, AudioBufferList *ioData);
typedef struct { AURenderCallback inputProc; void *inputProcRefCon; } AURenderCallbackStruct;
typedef void (*AudioUnitPropertyListenerProc)(void *inRefCon, AudioUnit inUnit, AudioUnitPropertyID inID, AudioUnitScope inScope, AudioUnitElement inElement);
#define kAudioUnitType_Output 0x61756f75u              // 'auou'
#define kAudioUnitSubType_DefaultOutput 0x64656620u    // 'def '
#define kAudioUnitSubType_HALOutput 0x6168616cu        // 'ahal'
#define kAudioUnitSubType_RemoteIO 0x72696f63u         // 'rioc'
#define kAudioUnitManufacturer_Apple 0x6170706cu       // 'appl'
#define kAudioUnitScope_Global 0u
#define kAudioUnitScope_Input 1u
#define kAudioUnitScope_Output 2u
#define kAudioUnitProperty_StreamFormat 8u
#define kAudioUnitProperty_AudioChannelLayout 19u
#define kAudioUnitProperty_SetRenderCallback 23u
#define kAudioOutputUnitProperty_CurrentDevice 2000u
#define kAudioOutputUnitProperty_EnableIO 2003u
#define kAudioOutputUnitProperty_SetInputCallback 2005u
#define kAudioUnitErr_InvalidProperty (-10879)
#define kAudioUnitErr_InvalidParameter (-10878)
#define kAudioUnitErr_InvalidElement (-10877)
#define kAudioUnitErr_FailedInitialization (-10875)
#define kAudioUnitErr_FormatNotSupported (-10868)
#define kAudioUnitErr_Uninitialized (-10867)
#define kAudioUnitErr_InvalidScope (-10866)
#define kAudioUnitErr_PropertyNotWritable (-10865)
#define kAudioUnitErr_InvalidPropertyValue (-10851)
#define kAudioComponentErr_InstanceInvalidated (-66749)
AudioComponent AudioComponentFindNext(AudioComponent inComponent, const AudioComponentDescription *inDesc);
OSStatus AudioComponentInstanceNew(AudioComponent inComponent, AudioComponentInstance *outInstance);
OSStatus AudioComponentInstanceDispose(AudioComponentInstance inInstance);
OSStatus AudioUnitInitialize(AudioUnit inUnit);
OSStatus AudioUnitUninitialize(AudioUnit inUnit);
OSStatus AudioUnitGetProperty(AudioUnit inUnit, AudioUnitPropertyID inID, AudioUnitScope inScope, AudioUnitElement inElement, void *outData, UInt32 *ioDataSize);
OSStatus AudioUnitSetProperty(AudioUnit inUnit, AudioUnitPropertyID inID, AudioUnitScope inScope, AudioUnitElement inElement, const void *inData, UInt32 inDataSize);
OSStatus AudioUnitAddPropertyListener(AudioUnit inUnit, AudioUnitPropertyID inID, AudioUnitPropertyListenerProc inProc, void *inProcUserData);
OSStatus AudioUnitRemovePropertyListenerWithUserData(AudioUnit inUnit, AudioUnitPropertyID inID, AudioUnitPropertyListenerProc inProc, void *inProcUserData);
OSStatus AudioUnitRender(AudioUnit inUnit, AudioUnitRenderActionFlags *ioActionFlags, const AudioTimeStamp *inTimeStamp, UInt32 inOutputBusNumber, UInt32 inNumberFrames, AudioBufferList *ioData);
OSStatus AudioOutputUnitStart(AudioUnit ci);
OSStatus AudioOutputUnitStop(AudioUnit ci);

// ---- AudioConverter: AAC to PCM (see above) ----
typedef struct dm_audio_converter *AudioConverterRef;
typedef UInt32 AudioConverterPropertyID;
typedef OSStatus (*AudioConverterComplexInputDataProc)(AudioConverterRef inAudioConverter, UInt32 *ioNumberDataPackets, AudioBufferList *ioData,
                                                       AudioStreamPacketDescription **outDataPacketDescription, void *inUserData);
#define kAudioConverterDecompressionMagicCookie 0x646d6763u   // 'dmgc'
#define kAudioConverterErr_FormatNotSupported 0x666d743f      // 'fmt?'
#define kAudioConverterErr_PropertyNotSupported 0x70726f70    // 'prop'
#define kAudioConverterErr_InvalidOutputSize 0x696e737a       // 'insz'
#define kAudioConverterErr_RequiresPacketDescriptionsError 0x68706b64   // 'hpkd'
#define kAudioCodecUnsupportedFormatError 0x21646174          // '!dat': a magic cookie the decoder does not take
#define kAudioCodecBadDataError 0x62616461                    // 'bada': a packet the decoder could not decode (its frame is concealed)
#define kAudio_ParamError (-50)
#define kAudio_MemFullError (-108)
OSStatus AudioConverterNew(const AudioStreamBasicDescription *inSourceFormat, const AudioStreamBasicDescription *inDestinationFormat, AudioConverterRef *outAudioConverter);
OSStatus AudioConverterDispose(AudioConverterRef inAudioConverter);
OSStatus AudioConverterReset(AudioConverterRef inAudioConverter);
OSStatus AudioConverterSetProperty(AudioConverterRef inAudioConverter, AudioConverterPropertyID inPropertyID, UInt32 inPropertyDataSize, const void *inPropertyData);
OSStatus AudioConverterFillComplexBuffer(AudioConverterRef inAudioConverter, AudioConverterComplexInputDataProc inInputDataProc, void *inInputDataProcUserData,
                                         UInt32 *ioOutputDataPacketSize, AudioBufferList *outOutputData, AudioStreamPacketDescription *outPacketDescription);
