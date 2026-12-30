#!/usr/bin/env python3
"""wavcheck.py - verify the sndhda tone in a qemu -audiodev wav capture.

The KLD sndhda container plays one buffer of a 440 Hz tone through the real
ALSA HDA PCM; the HDA controller loops the BDL, so the tone repeats for as long
as qemu runs and lands in the wav written by `-audiodev wav,id=a0,path=...`.

This is the host half of the proof: the guest can only report that it drove the
PCM (the [kldtest] PASS); only the wav shows that samples with the right
frequency actually reached the emulated codec.

qemu writes the RIFF header and then streams samples, but it only finalises the
header on a clean exit: stop qemu with SIGTERM (QEMU's normal quit), not -9, or
the last buffered chunk - and possibly the whole file - is lost.

Exit status: 0 = tone present, 1 = no samples / unreadable, 2 = samples but no
tone.

Usage: wavcheck.py FILE [--expect HZ]
"""

import sys

import math
import struct


def read_samples(path):
    data = open(path, "rb").read()
    fmt = {"ch": 2, "rate": 48000, "width": 2}
    off = 0
    if data[:4] == b"RIFF":
        i = 12
        while i + 8 <= len(data):
            cid = data[i:i + 4]
            csz = struct.unpack("<I", data[i + 4:i + 8])[0]
            body = data[i + 8:i + 8 + csz] if csz and i + 8 + csz <= len(data) else data[i + 8:]
            if cid == b"fmt " and len(body) >= 16:
                _, ch, rate = struct.unpack("<HHI", body[:8])
                bits = struct.unpack("<H", body[14:16])[0]
                fmt = {"ch": ch, "rate": rate, "width": max(1, bits // 8)}
            elif cid == b"data":
                off = i + 8
                break
            i += 8 + csz + (csz & 1)
        if off == 0:
            off = len(data)
    raw = data[off:]
    if fmt["width"] == 2:
        samples, scale = struct.unpack("<%dh" % (len(raw) // 2), raw), 32768.0
    elif fmt["width"] == 4:
        samples, scale = struct.unpack("<%di" % (len(raw) // 4), raw), 2147483648.0
    else:
        return fmt, [], 1.0
    return fmt, list(samples), scale


def goertzel(x, f, fs):
    coeff = 2 * math.cos(2 * math.pi * f / fs)
    s1 = s2 = 0.0
    for v in x:
        s0 = v + coeff * s1 - s2
        s2, s1 = s1, s0
    return s1 * s1 + s2 * s2 - coeff * s1 * s2


def main(argv):
    if len(argv) < 2:
        print(__doc__)
        return 1
    path = argv[1]
    expect = 440.0
    if "--expect" in argv:
        expect = float(argv[argv.index("--expect") + 1])

    fmt, samples, scale = read_samples(path)
    nch, rate = fmt["ch"], fmt["rate"]
    if not samples or not rate:
        print(f"{path}: no samples")
        return 1
    dur = len(samples) / nch / rate
    print(f"{path}: {fmt['width'] * 8}-bit, {nch} ch, {rate} Hz, {dur:.2f} s")

    chans = [samples[c::nch] for c in range(nch)]
    for c, d in enumerate(chans):
        if not d:
            continue
        rms = math.sqrt(sum(x * x for x in d) / len(d)) / scale * 32767
        peak = max(abs(x) for x in d) / scale * 32767
        print(f"  ch{c}: rms={rms:8.2f} peak={peak:8.2f}")

    # find the loudest 0.25 s window (the tone may start after silence)
    win = max(1, rate // 4)
    best = (0, 0, -1)
    for c, d in enumerate(chans):
        for i in range(0, max(1, len(d) - win), win):
            e = sum(x * x for x in d[i:i + win])
            if e > best[2]:
                best = (c, i, e)
    c, i, _ = best
    seg = chans[c][i:i + win]
    mean = sum(seg) / len(seg)
    seg = [x - mean for x in seg]
    rms = math.sqrt(sum(x * x for x in seg) / len(seg)) / scale * 32767

    # The test waveform is a triangle-ish integer sine: rich in odd harmonics,
    # so a spectral peak can land on a harmonic or on a leakage bin. The
    # zero-crossing rate is exact for a zero-mean periodic signal (two crossings
    # per period), so that is the frequency this reports.
    zc = sum(1 for j in range(1, len(seg)) if (seg[j - 1] < 0) != (seg[j] < 0))
    freq = zc / 2.0 * rate / len(seg)
    peak_bin = max(range(100, 2001, 10), key=lambda f: goertzel(seg, f, rate))
    print(f"  loudest ch{c} @frame {i}: rms={rms:.2f} "
          f"zero-cross={freq:.1f} Hz spectral-peak={peak_bin} Hz")

    lo, hi = expect * 0.9, expect * 1.1
    if rms <= 100:
        print("TONE NOT PRESENT (silent)")
        return 2
    if not (lo <= freq <= hi):
        print(f"TONE NOT PRESENT (frequency {freq:.1f} Hz, expected ~{expect:.0f})")
        return 2
    print(f"TONE OK: non-silent, {freq:.1f} Hz (~{expect:.0f} Hz)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
