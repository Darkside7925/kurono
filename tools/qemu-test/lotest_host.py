#!/usr/bin/env python3
# lotest_host.py LOG MONITOR - the host half of `kurono.lotest=1 kurono.lotest.net=1`.
# serves 127.0.0.1:18472 (the guest reaches it as 10.0.2.2), and once the guest
# listens, forwards two host ports into it: four http clients on :8080 and one
# connection to a port nobody listens on, which must be refused.
import os, socket, sys, threading, time

log, mon = sys.argv[1], sys.argv[2]
WEB, CLOSED = 18481, 18482

def fnv(data):
    h = 2166136261
    for c in data:
        h = ((h ^ c) * 16777619) & 0xFFFFFFFF
    return h

def pattern(n, seed):
    return bytes((i * 31 + (i >> 9) + seed) & 0xFF for i in range(n))

def serve(c):
    try:
        head = b""
        while b"\n" not in head:
            d = c.recv(1)
            if not d:
                return
            head += d
        word = head.split()
        if word[0] == b"GET":
            c.recv(100)
            c.sendall(b"HTTP/1.0 200 OK\r\n\r\nhello from the host\n")
        elif word[0] == b"SLOW":
            n = int(word[1])
            time.sleep(6)
            got = bytearray()
            while len(got) < n:
                d = c.recv(65536)
                if not d:
                    break
                got += d
            reply = b"sum=%08x len=%08d\n" % (fnv(got), len(got))
            print("host: SLOW received %d of %d" % (len(got), n), flush=True)
            c.sendall(reply[:9])
            time.sleep(0.7)
            c.sendall(reply[9:])
        elif word[0] == b"TAKE":
            c.sendall(pattern(int(word[1]), 5))
            print("host: TAKE sent", flush=True)
    except OSError as e:
        print("host: connection error", e, flush=True)
    finally:
        c.close()

def server():
    s = socket.socket()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 16384)
    s.bind(("127.0.0.1", 18472))
    s.listen(8)
    while True:
        c, _ = s.accept()
        threading.Thread(target=serve, args=(c,), daemon=True).start()

def seen(mark):
    try:
        return mark in open(log, "rb").read()
    except OSError:
        return False

def fetch(out, i):
    try:
        c = socket.create_connection(("127.0.0.1", WEB), timeout=60)
        c.sendall(b"GET / HTTP/1.0\r\n\r\n")
        got = bytearray()
        while True:
            d = c.recv(65536)
            if not d:
                break
            got += d
        c.close()
        body = bytes(got).split(b"\r\n\r\n", 1)[1]
        out[i] = len(body) == 2 * 1024 * 1024 and body == pattern(len(body), 7)
    except (OSError, IndexError) as e:
        print("host: client", i, e, flush=True)

threading.Thread(target=server, daemon=True).start()
end = time.time() + 280
while not seen(b"[lotest] net listening"):
    if time.time() > end or seen(b"[lotest] DONE"):
        sys.exit("host: guest never listened")
    time.sleep(0.5)

m = socket.socket(socket.AF_UNIX)
m.connect(mon)
m.sendall(b"hostfwd_add tcp:127.0.0.1:%d-:8080\n" % WEB)
m.sendall(b"hostfwd_add tcp:127.0.0.1:%d-:9\n" % CLOSED)
time.sleep(1)

t0 = time.time()
try:
    c = socket.create_connection(("127.0.0.1", CLOSED), timeout=8)
    c.settimeout(8)
    ok = c.recv(1) == b""
    c.close()
except socket.timeout:
    ok = False
except ConnectionError:
    ok = True
print("host: closed guest port %s (%.1fs)" % ("refused PASS" if ok else "hung FAIL", time.time() - t0), flush=True)

res = [False] * 4
ts = [threading.Thread(target=fetch, args=(res, i)) for i in range(4)]
for t in ts:
    t.start()
for t in ts:
    t.join()
print("host: 4 clients %s" % ("PASS" if all(res) else "FAIL %s" % res), flush=True)
while not seen(b"[lotest] DONE") and time.time() < end:
    time.sleep(1)
# end
