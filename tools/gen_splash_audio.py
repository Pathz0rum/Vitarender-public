#!/usr/bin/env python3
"""Encode a splash boot audio clip into standard QOA and emit src/vren_splash_audio.h.

Uses ffmpeg to decode any input format (mp3, wav, ogg, flac, etc.) to 48 kHz
stereo 16-bit PCM, optionally normalizes peak cleanly without clipping, encodes
using the public-domain/MIT Quite OK Audio (QOA) specification (~3.2 bits/sample,
~115 KiB for 3.0s stereo 48 kHz), verifies round-trip SNR, and writes a C header.

Usage:
  python gen_splash_audio.py <input_audio> [--out src/vren_splash_audio.h] [--target-db -0.5]
"""
import argparse
import math
import os
import struct
import subprocess
import sys

QOA_SLICE_LEN = 20
QOA_MAX_SLICES = 256
QOA_FRAME_LEN = QOA_MAX_SLICES * QOA_SLICE_LEN  # 5120 samples per channel per frame
QOA_LMS_LEN = 4

QOA_QUANT_TAB = [
    7, 7, 7, 5, 5, 3, 3, 1,
    0,
    0, 2, 2, 4, 4, 6, 6, 6,
]

QOA_SCALEFACTOR_TAB = [
    1, 7, 21, 45, 84, 138, 211, 304, 421, 562, 731, 928, 1157, 1419, 1715, 2048,
]

QOA_RECIPROCAL_TAB = [
    65536, 9363, 3121, 1457, 781, 475, 311, 216, 156, 117, 90, 71, 57, 47, 39, 32,
]

QOA_DEQUANT_TAB = [
    [1, -1, 3, -3, 5, -5, 7, -7],
    [5, -5, 18, -18, 32, -32, 49, -49],
    [16, -16, 53, -53, 95, -95, 147, -147],
    [34, -34, 113, -113, 203, -203, 315, -315],
    [63, -63, 210, -210, 378, -378, 588, -588],
    [104, -104, 345, -345, 621, -621, 966, -966],
    [158, -158, 528, -528, 950, -950, 1477, -1477],
    [228, -228, 760, -760, 1368, -1368, 2128, -2128],
    [316, -316, 1053, -1053, 1895, -1895, 2947, -2947],
    [422, -422, 1405, -1405, 2529, -2529, 3934, -3934],
    [548, -548, 1828, -1828, 3290, -3290, 5117, -5117],
    [696, -696, 2320, -2320, 4176, -4176, 6496, -6496],
    [868, -868, 2893, -2893, 5207, -5207, 8099, -8099],
    [1064, -1064, 3548, -3548, 6386, -6386, 9933, -9933],
    [1286, -1286, 4288, -4288, 7718, -7718, 12005, -12005],
    [1536, -1536, 5120, -5120, 9216, -9216, 14336, -14336],
]


def qoa_div(v: int, sf_idx: int) -> int:
    reciprocal = QOA_RECIPROCAL_TAB[sf_idx]
    n = (v * reciprocal + (1 << 15)) >> 16
    if v > 0:
        n += 1
    elif v < 0:
        n -= 1
    if n > 0:
        n -= 1
    elif n < 0:
        n += 1
    return n


def encode_qoa(samples: list[int], channels: int, sample_rate: int) -> bytes:
    """Encode interleaved int16 PCM into standard QOA bitstream."""
    total_frames = len(samples) // channels
    out = bytearray()
    out += b"qoaf"
    out += struct.pack(">I", total_frames)

    # Initial LMS state per channel (standard QOA init)
    hist = [[0, 0, 0, 0] for _ in range(channels)]
    weights = [[0, 0, -(1 << 13), (1 << 14)] for _ in range(channels)]
    prev_sf = [0] * channels

    quant_tab = QOA_QUANT_TAB
    dequant_tab = QOA_DEQUANT_TAB
    recip_tab = QOA_RECIPROCAL_TAB

    for frame_start in range(0, total_frames, QOA_FRAME_LEN):
        frame_len = min(QOA_FRAME_LEN, total_frames - frame_start)
        slices_per_ch = (frame_len + QOA_SLICE_LEN - 1) // QOA_SLICE_LEN
        frame_size = 8 + channels * 16 + slices_per_ch * channels * 8

        # Frame header: 8-bit ch, 24-bit sr, 16-bit fsamples, 16-bit fsize
        hdr = (channels << 56) | (sample_rate << 32) | (frame_len << 16) | frame_size
        out += struct.pack(">Q", hdr)

        # LMS state per channel: 4x int16 history, 4x int16 weights
        for c in range(channels):
            out += struct.pack(">4h4h", *hist[c], *weights[c])

        # Interleaved slices per channel
        for s_off in range(0, frame_len, QOA_SLICE_LEN):
            slen = min(QOA_SLICE_LEN, frame_len - s_off)
            base_idx = (frame_start + s_off) * channels

            for c in range(channels):
                ch_samples = [samples[base_idx + i * channels + c] for i in range(slen)]

                best_rank = (1 << 63) - 1
                best_slice = 0
                best_hist = None
                best_weights = None
                best_sf = 0

                h0_init, h1_init, h2_init, h3_init = hist[c]
                w0_init, w1_init, w2_init, w3_init = weights[c]
                psf = prev_sf[c]

                for sfi in range(16):
                    sf = (sfi + psf) & 15
                    h0, h1, h2, h3 = h0_init, h1_init, h2_init, h3_init
                    w0, w1, w2, w3 = w0_init, w1_init, w2_init, w3_init
                    dq_row = dequant_tab[sf]
                    recip = recip_tab[sf]

                    sl = sf
                    cur_rank = 0
                    aborted = False

                    for samp in ch_samples:
                        pred = (h0 * w0 + h1 * w1 + h2 * w2 + h3 * w3) >> 13
                        resid = samp - pred

                        # qoa_div inline
                        n = (resid * recip + 32768) >> 16
                        if resid > 0:
                            n += 1
                        elif resid < 0:
                            n -= 1
                        if n > 0:
                            n -= 1
                        elif n < 0:
                            n += 1

                        if n < -8:
                            n = -8
                        elif n > 8:
                            n = 8
                        q = quant_tab[n + 8]
                        dq = dq_row[q]
                        rec = pred + dq
                        if rec < -32768:
                            rec = -32768
                        elif rec > 32767:
                            rec = 32767

                        # LMS update
                        delta = dq >> 4
                        w0 += -delta if h0 < 0 else delta
                        w1 += -delta if h1 < 0 else delta
                        w2 += -delta if h2 < 0 else delta
                        w3 += -delta if h3 < 0 else delta
                        h0, h1, h2, h3 = h1, h2, h3, rec

                        # Penalty for unstable weights + squared error
                        wsum = (w0 * w0 + w1 * w1 + w2 * w2 + w3 * w3) >> 18
                        wpen = wsum - 0x8FF
                        if wpen < 0:
                            wpen = 0
                        err = samp - rec
                        cur_rank += err * err + wpen * wpen
                        if cur_rank >= best_rank:
                            aborted = True
                            break

                        sl = (sl << 3) | q

                    if not aborted:
                        best_rank = cur_rank
                        best_slice = sl
                        best_hist = [h0, h1, h2, h3]
                        best_weights = [w0, w1, w2, w3]
                        best_sf = sf

                if slen < QOA_SLICE_LEN:
                    best_slice <<= (QOA_SLICE_LEN - slen) * 3

                hist[c] = best_hist
                weights[c] = best_weights
                prev_sf[c] = best_sf
                out += struct.pack(">Q", best_slice)

    return bytes(out)


def decode_qoa(data: bytes) -> tuple[list[int], int, int]:
    """Reference QOA decoder matching the C implementation bit-for-bit."""
    assert data[:4] == b"qoaf"
    total_frames = struct.unpack_from(">I", data, 4)[0]
    pos = 8
    out_samples = []
    channels = 0
    sample_rate = 0

    while pos < len(data):
        hdr = struct.unpack_from(">Q", data, pos)[0]
        pos += 8
        channels = (hdr >> 56) & 0xFF
        sample_rate = (hdr >> 32) & 0xFFFFFF
        frame_len = (hdr >> 16) & 0xFFFF
        frame_size = hdr & 0xFFFF
        _ = frame_size

        hist = []
        weights = []
        for _c in range(channels):
            vals = struct.unpack_from(">4h4h", data, pos)
            pos += 16
            hist.append(list(vals[:4]))
            weights.append(list(vals[4:]))

        frame_pcm = [0] * (frame_len * channels)
        for s_off in range(0, frame_len, QOA_SLICE_LEN):
            slen = min(QOA_SLICE_LEN, frame_len - s_off)
            for c in range(channels):
                sl = struct.unpack_from(">Q", data, pos)[0]
                pos += 8
                sf = (sl >> 60) & 0xF
                dq_row = QOA_DEQUANT_TAB[sf]
                h0, h1, h2, h3 = hist[c]
                w0, w1, w2, w3 = weights[c]
                for i in range(slen):
                    pred = (h0 * w0 + h1 * w1 + h2 * w2 + h3 * w3) >> 13
                    q = (sl >> (57 - i * 3)) & 7
                    dq = dq_row[q]
                    rec = pred + dq
                    if rec < -32768:
                        rec = -32768
                    elif rec > 32767:
                        rec = 32767
                    frame_pcm[(s_off + i) * channels + c] = rec
                    delta = dq >> 4
                    w0 += -delta if h0 < 0 else delta
                    w1 += -delta if h1 < 0 else delta
                    w2 += -delta if h2 < 0 else delta
                    w3 += -delta if h3 < 0 else delta
                    h0, h1, h2, h3 = h1, h2, h3, rec
                hist[c] = [h0, h1, h2, h3]
                weights[c] = [w0, w1, w2, w3]
        out_samples.extend(frame_pcm)

    assert len(out_samples) == total_frames * channels
    return out_samples, channels, sample_rate


def load_pcm_ffmpeg(path: str, rate: int = 48000, channels: int = 2, max_sec: float = 3.0) -> list[int]:
    cmd = [
        "ffmpeg", "-v", "error",
        "-i", path,
        "-t", f"{max_sec:.6f}",
        "-ar", str(rate),
        "-ac", str(channels),
        "-f", "s16le",
        "-acodec", "pcm_s16le",
        "pipe:1",
    ]
    raw = subprocess.check_output(cmd)
    n = len(raw) // 2
    return list(struct.unpack(f"<{n}h", raw[: n * 2]))


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("input", help="Input audio file (mp3/wav/ogg/flac)")
    ap.add_argument("--out", default=None, help="Output C header path")
    ap.add_argument("--target-db", type=float, default=None, help="Optional peak normalize target dBFS (default: preserve original level)")
    ap.add_argument("--chunk", type=int, default=512, help="Pad/align frame count to audio chunk multiple (default 512)")
    args = ap.parse_args()

    out_path = args.out
    if not out_path:
        script_dir = os.path.dirname(os.path.abspath(__file__))
        out_path = os.path.normpath(os.path.join(script_dir, "..", "src", "vren_splash_audio.h"))

    rate = 48000
    channels = 2
    samples = load_pcm_ffmpeg(args.input, rate=rate, channels=channels, max_sec=3.0)
    frames = len(samples) // channels

    # Optional peak normalization (default: preserve original mastering level to avoid clipping)
    gain = 1.0
    if args.target_db is not None:
        peak = max((abs(s) for s in samples), default=1)
        target_peak = int(round(32767.0 * (10.0 ** (args.target_db / 20.0))))
        gain = min(target_peak / max(peak, 1), 4.0)
        if abs(gain - 1.0) > 1e-4:
            samples = [max(-32768, min(32767, int(round(s * gain)))) for s in samples]

    # Smooth 15ms tail fade-out to guarantee zero click on port close
    fade_n = min(int(rate * 0.015), frames)
    for i in range(fade_n):
        f = 0.5 * (1.0 + math.cos(math.pi * (i + 1) / fade_n))
        idx = (frames - fade_n + i) * channels
        for c in range(channels):
            samples[idx + c] = int(round(samples[idx + c] * f))

    # Pad to chunk multiple with silence
    rem = frames % args.chunk
    if rem:
        pad_frames = args.chunk - rem
        samples.extend([0] * (pad_frames * channels))
        frames += pad_frames

    qoa = encode_qoa(samples, channels, rate)
    dec, dec_ch, dec_sr = decode_qoa(qoa)
    assert dec_ch == channels and dec_sr == rate and len(dec) == len(samples)

    sig_pow = sum(s * s for s in samples)
    err_pow = sum((a - b) * (a - b) for a, b in zip(samples, dec))
    snr_db = 10.0 * math.log10(sig_pow / max(err_pow, 1))
    print(f"Input: {args.input}")
    print(f"Frames: {frames} ({frames/rate:.3f}s) @ {rate} Hz {channels}ch, gain={gain:.3f}x")
    print(f"QOA size: {len(qoa)} bytes ({len(qoa)/1024:.1f} KiB, {len(qoa)*8.0/(frames*channels):.2f} bits/sample)")
    print(f"Round-trip SNR: {snr_db:.2f} dB")

    with open(out_path, "w", encoding="ascii", newline="\n") as f:
        f.write("/* Auto-generated by VitaRender/tools/gen_splash_audio.py - do not edit manually. */\n")
        f.write("#ifndef VREN_SPLASH_AUDIO_H\n")
        f.write("#define VREN_SPLASH_AUDIO_H\n\n")
        f.write("#include <stdint.h>\n\n")
        f.write(f"#define VREN_SPLASH_AUD_RATE     {rate}u\n")
        f.write(f"#define VREN_SPLASH_AUD_CHANNELS {channels}u\n")
        f.write(f"#define VREN_SPLASH_AUD_FRAMES   {frames}u\n")
        f.write(f"#define VREN_SPLASH_AUD_QOA_SIZE {len(qoa)}u\n\n")
        f.write("static const uint8_t k_vren_splash_audio_qoa[VREN_SPLASH_AUD_QOA_SIZE] = {\n")
        for i in range(0, len(qoa), 16):
            chunk = qoa[i : i + 16]
            f.write("    " + ", ".join(f"0x{b:02X}" for b in chunk) + ",\n")
        f.write("};\n\n")
        f.write("#endif /* VREN_SPLASH_AUDIO_H */\n")

    print(f"Wrote {out_path}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
