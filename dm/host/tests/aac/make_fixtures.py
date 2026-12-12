#!/usr/bin/env python3
# Makes the AAC fixtures of t_aac_linux (dm/host/tests/aac/*.aacfx) from synthetic signals: tones and a sweep computed here, no recorded or game audio.
#   AAC-LC:          ffmpeg's own AAC encoder (-c:a aac, ADTS), a different encoder from the decoder under test, at rates where it keeps the waveform (at 64 kbit/s stereo it
#                    gives 8 dB SNR on these tones, with ffmpeg's decoder as with FDK's); the ADTS headers are stripped into raw frames and the
#                    AudioSpecificConfig is made from the first one, as an MP4 demuxer hands them over
#   HE-AAC v1 / v2:  the Fraunhofer FDK encoder (upstream fdk-aac, built outside this repository: cmake -DBUILD_SHARED_LIBS=ON, then --fdk-lib <path>/libfdk-aac.so), raw access
#                    units with explicit hierarchical signalling (object type 5 or 29 first in the AudioSpecificConfig, as MP4 files carry it)
# python3 make_fixtures.py --fdk-lib <libfdk-aac.so> [--out <folder>]   (ffmpeg on PATH; the committed files were made with ffmpeg 6.1.1 and fdk-aac v3.0.0)
# A fixture: "DMAACFX1", then little-endian u32s: rate, channels, AudioSpecificConfig bytes, encoder delay (output frames), input frames per channel, packets, output frames per
# packet, signal kind (0 tones, 1 linear sweep), then per channel (8 entries) frequency in Hz (a sweep: start | end << 16) and peak amplitude (of 32767); the AudioSpecificConfig;
# then each packet as a u32 length and its bytes. t_aac_linux.c reads it and computes the same signal.
import argparse, ctypes, math, os, struct, subprocess, sys, tempfile

TONES, SWEEP = 0, 1
RATES = [96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350]

def signal(kind, rate, frames, chans):   # chans: [(frequency or (f0, f1), amplitude)] per channel; interleaved int16 values
    out = []
    for i in range(frames):
        t = i / rate
        for f, a in chans:
            if kind == SWEEP: ph = 2 * math.pi * (f[0] * t + (f[1] - f[0]) * t * t / (2 * frames / rate))
            else: ph = 2 * math.pi * f * t
            out.append(int(round(a * math.sin(ph))))
    return out

def write_wav(path, rate, nch, pcm):
    data = struct.pack('<%dh' % len(pcm), *pcm)
    with open(path, 'wb') as f:
        f.write(b'RIFF' + struct.pack('<I', 36 + len(data)) + b'WAVEfmt ' + struct.pack('<IHHIIHH', 16, 1, nch, rate, rate * nch * 2, nch * 2, 16) + b'data' + struct.pack('<I', len(data)) + data)

def adts_frames(raw):   # ADTS -> (AudioSpecificConfig, raw frames)
    frames, asc, p = [], None, 0
    while p + 7 <= len(raw):
        if raw[p] != 0xff or raw[p + 1] & 0xf0 != 0xf0: sys.exit('make_fixtures: lost ADTS sync at %d' % p)
        prot_absent = raw[p + 1] & 1
        prof, fi, cc = raw[p + 2] >> 6, raw[p + 2] >> 2 & 15, (raw[p + 2] & 1) << 2 | raw[p + 3] >> 6
        n = (raw[p + 3] & 3) << 11 | raw[p + 4] << 3 | raw[p + 5] >> 5
        hdr = 7 if prot_absent else 9
        if asc is None: asc = bytes([(prof + 1) << 3 | fi >> 1, (fi & 1) << 7 | cc << 3])
        frames.append(raw[p + hdr:p + n]); p += n
    return asc, frames

def write_fixture(path, rate, nch, asc, delay, frames_in, packets, per_packet, kind, chans):
    head = struct.pack('<8I', rate, nch, len(asc), delay, frames_in, len(packets), per_packet, kind)
    for c in range(8):
        f, a = chans[c] if c < len(chans) else (0, 0)
        head += struct.pack('<2I', f[0] | f[1] << 16 if isinstance(f, tuple) else f, a)   # a sweep: start | end << 16
    with open(path, 'wb') as out:
        out.write(b'DMAACFX1' + head + asc + b''.join(struct.pack('<I', len(p)) + p for p in packets))
    print('%s: %d Hz, %d channels, %d packets, %d bytes, delay %d, AudioSpecificConfig %s' % (os.path.basename(path), rate, nch, len(packets), os.path.getsize(path), delay, asc.hex()))

def lc(out, tmp, name, rate, kind, chans, seconds, kbps, layout=None, wav_order=None):
    frames = int(rate * seconds)
    order = wav_order or list(range(len(chans)))   # the WAV file's channel i is chans[order[i]]: ffmpeg takes WAV order and writes AAC (MPEG) order
    pcm = signal(kind, rate, frames, [chans[k] for k in order])
    wav, aac = os.path.join(tmp, name + '.wav'), os.path.join(tmp, name + '.adts')
    write_wav(wav, rate, len(chans), pcm)
    cmd = ['ffmpeg', '-v', 'error', '-y', '-i', wav] + (['-af', 'aformat=channel_layouts=' + layout] if layout else []) + ['-c:a', 'aac', '-b:a', '%dk' % kbps, '-f', 'adts', aac]
    subprocess.run(cmd, check=True)
    asc, packets = adts_frames(open(aac, 'rb').read())
    write_fixture(os.path.join(out, name + '.aacfx'), rate, len(chans), asc, 1024, frames, packets, 1024, kind, chans)   # ffmpeg's encoder primes with 1024 frames

class Info(ctypes.Structure):
    _fields_ = [('maxOutBufBytes', ctypes.c_uint), ('maxAncBytes', ctypes.c_uint), ('inBufFillLevel', ctypes.c_uint), ('inputChannels', ctypes.c_uint),
                ('frameLength', ctypes.c_uint), ('nDelay', ctypes.c_uint), ('nDelayCore', ctypes.c_uint), ('confBuf', ctypes.c_ubyte * 64), ('confSize', ctypes.c_uint)]
class BufDesc(ctypes.Structure):
    _fields_ = [('numBufs', ctypes.c_int), ('bufs', ctypes.POINTER(ctypes.c_void_p)), ('bufferIdentifiers', ctypes.POINTER(ctypes.c_int)),
                ('bufSizes', ctypes.POINTER(ctypes.c_int)), ('bufElSizes', ctypes.POINTER(ctypes.c_int))]
class InArgs(ctypes.Structure): _fields_ = [('numInSamples', ctypes.c_int), ('numAncBytes', ctypes.c_int)]
class OutArgs(ctypes.Structure): _fields_ = [('numOutBytes', ctypes.c_int), ('numInSamples', ctypes.c_int), ('numAncBytes', ctypes.c_int), ('bitResState', ctypes.c_int)]
AACENC_AOT, AACENC_BITRATE, AACENC_SAMPLERATE, AACENC_CHANNELMODE, AACENC_TRANSMUX, AACENC_SIGNALING_MODE, AACENC_AFTERBURNER = 0x100, 0x101, 0x103, 0x106, 0x300, 0x302, 0x200
IN_AUDIO_DATA, OUT_BITSTREAM_DATA, AACENC_ENCODE_EOF = 0, 3, 0x80

def buf(ptr, ident, size, el):
    return BufDesc(1, (ctypes.c_void_p * 1)(ctypes.cast(ptr, ctypes.c_void_p)), (ctypes.c_int * 1)(ident), (ctypes.c_int * 1)(size), (ctypes.c_int * 1)(el))

def he(out, lib, name, aot, rate, chans, seconds, bps):
    nch, frames = len(chans), int(rate * seconds)
    h = ctypes.c_void_p()
    if lib.aacEncOpen(ctypes.byref(h), 0, nch): sys.exit('make_fixtures: aacEncOpen failed')
    for p, v in ((AACENC_AOT, aot), (AACENC_SAMPLERATE, rate), (AACENC_CHANNELMODE, nch), (AACENC_BITRATE, bps), (AACENC_TRANSMUX, 0), (AACENC_SIGNALING_MODE, 2), (AACENC_AFTERBURNER, 1)):
        if lib.aacEncoder_SetParam(h, p, v): sys.exit('make_fixtures: aacEncoder_SetParam(%#x, %d) failed' % (p, v))
    if lib.aacEncEncode(h, None, None, None, None): sys.exit('make_fixtures: encoder initialisation failed')
    info = Info()
    if lib.aacEncInfo(h, ctypes.byref(info)): sys.exit('make_fixtures: aacEncInfo failed')
    asc = bytes(info.confBuf[:info.confSize])
    pcm = signal(TONES, rate, frames, chans)
    inbuf = (ctypes.c_short * len(pcm))(*pcm)
    outbuf = (ctypes.c_ubyte * 8192)()
    packets, pos, per = [], 0, info.frameLength
    while True:
        n = min(per * nch, len(pcm) - pos)
        src = ctypes.cast(ctypes.byref(inbuf, pos * 2), ctypes.c_void_p)
        ind, outd = buf(src, IN_AUDIO_DATA, max(n, 1) * 2, 2), buf(outbuf, OUT_BITSTREAM_DATA, 8192, 1)
        ia, oa = InArgs(n if n > 0 else -1, 0), OutArgs()
        err = lib.aacEncEncode(h, ctypes.byref(ind), ctypes.byref(outd), ctypes.byref(ia), ctypes.byref(oa))
        if err == AACENC_ENCODE_EOF: break
        if err: sys.exit('make_fixtures: aacEncEncode error %#x' % err)
        pos += oa.numInSamples
        if oa.numOutBytes: packets.append(bytes(outbuf[:oa.numOutBytes]))
    lib.aacEncClose(ctypes.byref(h))
    write_fixture(os.path.join(out, name + '.aacfx'), rate, nch, asc, info.nDelay, frames, packets, per, TONES, chans)

def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--fdk-lib', required=True, help='libfdk-aac.so of an upstream fdk-aac build (the encoder)')
    ap.add_argument('--out', default=os.path.dirname(os.path.abspath(__file__)))
    a = ap.parse_args()
    lib = ctypes.CDLL(a.fdk_lib)
    with tempfile.TemporaryDirectory() as tmp:
        lc(a.out, tmp, 'lc_mono_44k', 44100, SWEEP, [((200, 5000), 16000)], 0.4, 64)
        lc(a.out, tmp, 'lc_stereo_48k', 48000, TONES, [(440, 16000), (1000, 8000)], 0.3, 128)
        # 5.1 in MPEG order (C, L, R, Ls, Rs, LFE), given to ffmpeg in WAV order (L, R, C, LFE, Ls, Rs)
        lc(a.out, tmp, 'lc_51_48k', 48000, TONES, [(300, 9000), (500, 9000), (700, 9000), (900, 9000), (1100, 9000), (60, 9000)], 0.2, 384, '5.1', [1, 2, 0, 5, 3, 4])
        he(a.out, lib, 'he_stereo_48k', 5, 48000, [(440, 16000), (1000, 8000)], 0.5, 48000)
        he(a.out, lib, 'hev2_stereo_44k', 29, 44100, [(1000, 16000), (1000, 8000)], 0.5, 32000)

if __name__ == '__main__':
    main()
