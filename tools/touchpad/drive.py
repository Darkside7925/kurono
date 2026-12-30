#!/usr/bin/env python3
# boot the sim iso, let the simulated pad play its tracks, take screenshots at the
# marks, type before the typing tap, and keep the log. usage: drive.py ISO OUTDIR [secs]
import os, socket, subprocess, sys, time

iso, out = sys.argv[1], sys.argv[2]
limit = int(sys.argv[3]) if len(sys.argv) > 3 else 120
os.makedirs(out, exist_ok=True)
log, mon = out + "/serial.log", out + "/mon.sock"
for p in (log, mon):
    if os.path.exists(p):
        os.remove(p)
q = subprocess.Popen(["qemu-system-x86_64", "-enable-kvm", "-cpu", "host", "-smp", "4", "-m", "4096M",
                      "-machine", "pc", "-bios", "/usr/share/ovmf/OVMF.fd", "-nodefaults", "-device", "VGA,addr=0x3", "-boot", "d", "-cdrom", iso,
                      "-display", "none", "-no-reboot", "-serial", "file:" + log,
                      "-monitor", "unix:%s,server,nowait" % mon] + sys.argv[4:],
                     stdout=open(out + "/qemu.err", "w"), stderr=subprocess.STDOUT)


def hmp(cmd):
    s = socket.socket(socket.AF_UNIX)
    s.connect(mon)
    time.sleep(0.05)
    s.recv(4096)
    s.sendall((cmd + "\n").encode())
    time.sleep(0.15)
    s.close()


def text():
    try:
        return open(log, errors="replace").read()
    except OSError:
        return ""


def shot(name):
    hmp("screendump %s/%s.ppm" % (out, name))


done = set()
t0 = time.time()
try:
    while time.time() - t0 < limit and q.poll() is None:
        s = text()

        def at(key):
            if key in s and key not in done:
                done.add(key)
                return True
            return False

        if at("[tp-track] slow stroke"):
            shot("desktop")
        if at("[tp-track] workspace half way"):
            time.sleep(0.3)
            shot("ws_half")
        if at("[tp-track] overview half way"):
            time.sleep(0.4)
            shot("overview_half")
        if at("[tp-track] three finger swipe down"):
            shot("overview_open")
        if at("[tp-track] tap while typing"):
            for k in "abc":
                hmp("sendkey " + k)
        if at("[tp-track] done"):
            time.sleep(2)
            shot("end")
            break
        time.sleep(0.1)
finally:
    q.kill()
    q.wait()
print("seconds", int(time.time() - t0), "marks", len(done))
