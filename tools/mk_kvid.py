#!/usr/bin/env python3
"""mk_kvid.py - host-side transcoder: any video -> .kvid (Linux twin of transcode_to_kvid.ps1).

usage: mk_kvid.py IN OUT [--width W] [--fps N] [--quality Q] [--max-seconds S]
width 0 keeps the source width. frames are mjpeg, audio is s16le stereo 44100.
"""
import argparse, glob, os, struct, subprocess, sys, tempfile

ap = argparse.ArgumentParser()
ap.add_argument("inp"); ap.add_argument("out")
ap.add_argument("--width", type=int, default=480)
ap.add_argument("--fps", type=int, default=24)
ap.add_argument("--quality", type=int, default=5)
ap.add_argument("--max-seconds", type=float, default=0)
a = ap.parse_args()

def probe(k):
    r = subprocess.run(["ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries",
                        "stream=" + k, "-of", "csv=p=0", a.inp], capture_output=True, text=True)
    return r.stdout.strip()

sw, sh = int(probe("width")), int(probe("height"))
dw = a.width if a.width > 0 else sw
dw &= ~1
dh = (int(round(sh * dw / sw)) & ~1)
tl = ["-t", str(a.max_seconds)] if a.max_seconds else []
with tempfile.TemporaryDirectory() as tmp:
    subprocess.run(["ffmpeg", "-hide_banner", "-loglevel", "error", "-y", "-i", a.inp] + tl +
                   ["-vf", f"scale={dw}:{dh},fps={a.fps}", "-q:v", str(a.quality), "-an",
                    f"{tmp}/f_%06d.jpg"], check=True)
    pcm = f"{tmp}/a.pcm"
    r = subprocess.run(["ffmpeg", "-hide_banner", "-loglevel", "error", "-y", "-i", a.inp] + tl +
                       ["-vn", "-ac", "2", "-ar", "44100", "-f", "s16le", pcm])
    frames = sorted(glob.glob(f"{tmp}/f_*.jpg"))
    audio = open(pcm, "rb").read() if r.returncode == 0 and os.path.exists(pcm) else b""
    n = len(frames)
    spf = 44100 // a.fps
    apf = spf * 4
    has_a = len(audio) > 0
    payload = bytearray()
    idx = []
    cur = 48
    for i, f in enumerate(frames):
        j = open(f, "rb").read()
        off = cur; payload += j; cur += len(j)
        ao = asz = 0
        if has_a:
            ch = audio[i * apf:(i + 1) * apf]
            if i == n - 1: ch = audio[i * apf:]
            ch = ch + b"\0" * (apf - len(ch)) if len(ch) < apf else ch
            ao = cur; asz = len(ch); payload += ch; cur += asz
        idx.append((off, len(j), ao, asz, i * (1000000 // a.fps)))
    hdr = struct.pack("<4sIIHHIHHIHHIIQ", b"KVID", 1, 1 if has_a else 0, dw, dh, n, a.fps, 1,
                      44100 if has_a else 0, 2 if has_a else 0, 16 if has_a else 0,
                      48 + len(payload), n, 0)
    assert len(hdr) == 48, len(hdr)
    with open(a.out, "wb") as o:
        o.write(hdr); o.write(payload)
        for e in idx: o.write(struct.pack("<IIIIQQ", e[0], e[1], e[2], e[3], e[4], 0))
print(f"{a.out}: {dw}x{dh} {n} frames @{a.fps} audio={has_a}")
