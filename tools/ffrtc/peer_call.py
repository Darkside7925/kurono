#!/usr/bin/env python3
"""Host WebRTC peer for the Kurono Firefox call test (aiortc)."""
import argparse, asyncio, base64, fractions, json, math, os, struct, sys, threading, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import av
from aiortc import RTCPeerConnection, RTCSessionDescription, VideoStreamTrack, AudioStreamTrack

AUDIO_RATE = 48000
AUDIO_FRAMES = 960
VIDEO_W, VIDEO_H, VIDEO_FPS = 320, 240, 30

class ToneTrack(AudioStreamTrack):
    kind = "audio"
    def __init__(self):
        super().__init__()
        self.t = 0.0
        self.pts = 0
    async def recv(self):
        await asyncio.sleep(AUDIO_FRAMES / AUDIO_RATE)
        frame = av.AudioFrame(format="s16", layout="stereo", samples=AUDIO_FRAMES)
        buf = bytearray(AUDIO_FRAMES * 4)
        for i in range(AUDIO_FRAMES):
            v = int(9000 * math.sin(2 * math.pi * 440.0 * (self.pts + i) / AUDIO_RATE))
            struct.pack_into("<hh", buf, i * 4, v, v)
        frame.planes[0].update(bytes(buf))
        frame.pts = self.pts
        frame.sample_rate = AUDIO_RATE
        try: frame.time_base = fractions.Fraction(1, AUDIO_RATE)
        except Exception: pass
        self.pts += AUDIO_FRAMES
        return frame

class BarTrack(VideoStreamTrack):
    kind = "video"
    def __init__(self):
        super().__init__()
        self.pts = 0
    async def recv(self):
        await asyncio.sleep(1.0 / VIDEO_FPS)
        frame = av.VideoFrame(VIDEO_W, VIDEO_H, "rgb24")
        row = bytearray(VIDEO_W * 3)
        x = (self.pts // 3) % (VIDEO_W - 20)
        for i in range(VIDEO_W * 3):
            row[i] = 200 if (i // 3) >= x and (i // 3) < x + 20 else (20 + (i * 7) % 80)
        data = bytearray()
        for y in range(VIDEO_H):
            if y % 40 == 0:
                data.extend(b"\x40\x40\xc0" * VIDEO_W)
            else:
                data.extend(row)
        frame.planes[0].update(bytes(data))
        frame.pts = self.pts
        try: frame.time_base = fractions.Fraction(1, 90000)
        except Exception: pass
        self.pts += 90000 // VIDEO_FPS
        return frame

def audio_level(frame):
    raw = bytes(frame.planes[0])
    n = len(raw) // 2
    if n == 0: return 0.0, 0
    fmt = frame.format.name
    if fmt == "s16":
        vals = struct.unpack("<" + "h" * n, raw[:n * 2])
        peak = max(abs(v) for v in vals) / 32768.0
        rms = math.sqrt(sum(v * v for v in vals) / n) / 32768.0
    elif fmt == "flt":
        vals = struct.unpack("<" + "f" * n, raw[:n * 4])
        peak = max(abs(v) for v in vals)
        rms = math.sqrt(sum(v * v for v in vals) / n)
    elif fmt == "s32":
        vals = struct.unpack("<" + "i" * n, raw[:n * 4])
        peak = max(abs(v) for v in vals) / 2147483648.0
        rms = math.sqrt(sum(v * v for v in vals) / n) / 2147483648.0
    else:
        return 0.0, n
    return peak, rms

class PeerState:
    def __init__(self, loop):
        self.loop = loop
        self.pc = None
        self.remote_audio_peak = 0.0
        self.remote_audio_rms = 0.0
        self.remote_audio_frames = 0
        self.remote_video_frames = 0
        self.remote_video_last = (0, 0)
        self.client_stats = None
        self.done = threading.Event()

STATE = None

async def handle_offer(data):
    pc = RTCPeerConnection()
    STATE.pc = pc
    @pc.on("track")
    def on_track(track):
        async def consume():
            while True:
                try:
                    frame = await track.recv()
                except Exception:
                    break
                if track.kind == "audio":
                    peak, rms = audio_level(frame)
                    if peak > STATE.remote_audio_peak: STATE.remote_audio_peak = peak
                    if rms > STATE.remote_audio_rms: STATE.remote_audio_rms = rms
                    STATE.remote_audio_frames += 1
                else:
                    STATE.remote_video_frames += 1
                    STATE.remote_video_last = (frame.width, frame.height)
        asyncio.create_task(consume())
    await pc.setRemoteDescription(RTCSessionDescription(**data))
    pc.addTrack(ToneTrack())
    pc.addTrack(BarTrack())
    @pc.on("connectionstatechange")
    async def on_state():
        print("host pc state", pc.connectionState, flush=True)
    answer = await pc.createAnswer()
    await pc.setLocalDescription(answer)
    return {"sdp": pc.localDescription.sdp, "type": pc.localDescription.type}

class Handler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args): pass
    def do_GET(self):
        if self.path.startswith("/call.html") or self.path.startswith("/pages/"):
            if self.path.startswith("/pages/"):
                p = os.path.join(os.path.dirname(__file__), "pages", os.path.basename(self.path.split("?", 1)[0]))
            else:
                p = os.path.join(os.path.dirname(__file__), "call.html")
            if not os.path.isfile(p):
                self.send_response(404); self.end_headers(); return
            data = open(p, "rb").read()
            self.send_response(200); self.send_header("Content-Type", "text/html"); self.send_header("Content-Length", str(len(data))); self.end_headers(); self.wfile.write(data)
        elif self.path.startswith("/status"):
            st = {"audio_peak": STATE.remote_audio_peak, "audio_rms": STATE.remote_audio_rms,
                  "audio_frames": STATE.remote_audio_frames, "video_frames": STATE.remote_video_frames,
                  "video_size": STATE.remote_video_last, "client": STATE.client_stats}
            self.send_json(st)
        else:
            self.send_response(404); self.end_headers()
    def send_json(self, obj):
        data = json.dumps(obj).encode()
        self.send_response(200); self.send_header("Content-Type", "application/json"); self.send_header("Content-Length", str(len(data))); self.end_headers(); self.wfile.write(data)
    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0"))
        body = self.rfile.read(n)
        if self.path == "/offer":
            data = json.loads(body.decode())
            fut = asyncio.run_coroutine_threadsafe(handle_offer(data), STATE.loop)
            ans = fut.result(timeout=45)
            self.send_json(ans)
        elif self.path == "/clientstat":
            STATE.client_stats = json.loads(body.decode())
            print("client stat", STATE.client_stats, flush=True)
            self.send_json({"ok": True})
            STATE.done.set()
        else:
            self.send_response(404); self.end_headers()

async def summary_loop():
    t0 = time.time()
    while not STATE.done.is_set() and time.time() - t0 < 1800:
        await asyncio.sleep(5)
        print("host status", {"audio_peak": round(STATE.remote_audio_peak, 4), "audio_frames": STATE.remote_audio_frames,
                              "video_frames": STATE.remote_video_frames}, flush=True)

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=18092)
    args = ap.parse_args()
    loop = asyncio.new_event_loop()
    global STATE
    STATE = PeerState(loop)
    asyncio.set_event_loop(loop)
    srv = ThreadingHTTPServer(("0.0.0.0", args.port), Handler)
    t = threading.Thread(target=srv.serve_forever, daemon=True); t.start()
    print("peer listening", args.port, flush=True)
    try:
        loop.run_until_complete(summary_loop())
    finally:
        srv.shutdown()
    ok = (STATE.client_stats or {}).get("ok") and STATE.remote_audio_frames > 100 and STATE.remote_video_frames > 100 and STATE.remote_audio_peak > 0.001
    print("PEER RESULT", "PASS" if ok else "FAIL", {"remote_audio_frames": STATE.remote_audio_frames,
          "remote_audio_peak": round(STATE.remote_audio_peak, 4), "remote_video_frames": STATE.remote_video_frames,
          "client": STATE.client_stats}, flush=True)

if __name__ == "__main__":
    main()
