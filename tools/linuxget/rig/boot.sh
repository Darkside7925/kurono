#!/bin/bash
# boot.sh alpine|debian: boot the result of run.sh the way kurono does: kernel (alpine: the official
# vmlinuz-virt, debian: DEBKERN.BIN) + ALPINIT.BIN / DEBINIT.BIN as initrd + the built image as the
# virtio disk, cmdline "console=hvc0 kroot=/dev/vda", a virtio console with hvc0 (console, logged to a
# file) and hvc1 (the host agent channel, a unix socket).
set -e
D=${1:?usage: boot.sh alpine|debian}
RIG=${RIG:-$HOME/kw/imggen/tmp/setup-dl/rig}
W=$RIG/$D
MEM=${MEM:-2048}; SMP=${SMP:-2}
case $D in
    alpine) K=$RIG/vmlinuz-virt; I=$W/out/ALPINIT.BIN ;;
    debian) K=$W/out/DEBKERN.BIN; I=$W/out/DEBINIT.BIN ;;
    *) echo "boot.sh: alpine or debian" >&2; exit 1 ;;
esac
for f in "$K" "$I" "$W/img"; do [ -e "$f" ] || { echo "boot.sh: missing $f (run run.sh $D first)" >&2; exit 1; }; done
rm -f "$W"/hvc*.sock "$W/hvc0.log" "$W/boot.log"
export TMPDIR=$W
qemu-system-x86_64 -enable-kvm -cpu host -m $MEM -smp $SMP \
    -kernel "$K" -initrd "$I" -append "console=hvc0 kroot=/dev/vda $KBARGS" \
    -drive file="$W/img",if=virtio,format=raw,snapshot=on \
    -netdev user,id=n0 -device virtio-net-pci,netdev=n0 \
    -device virtio-serial-pci,id=vs,max_ports=5 \
    -chardev file,id=c0,path="$W/hvc0.log" -device virtconsole,chardev=c0,bus=vs.0,nr=0 \
    -chardev socket,id=c1,path="$W/hvc1.sock",server=on,wait=off -device virtconsole,chardev=c1,bus=vs.0,nr=1 \
    -display none -serial file:"$W/boot.log" -no-reboot &
QP=$!
trap 'kill $QP 2>/dev/null' EXIT
python3 -I - "$W/hvc1.sock" "$W/hvc0.log" "$D" <<'PY'
import socket, sys, time, os
sock, con, distro = sys.argv[1:4]
t0 = time.time()
while not os.path.exists(sock):
    if time.time() - t0 > 20: sys.exit("no agent socket")
    time.sleep(0.2)
s = socket.socket(socket.AF_UNIX); s.connect(sock); s.settimeout(1)
buf = b""
def lines(limit):
    global buf
    end = time.time() + limit
    while time.time() < end:
        while b"\n" in buf:
            l, buf = buf.split(b"\n", 1)
            yield l.decode(errors="replace").strip()
        try:
            d = s.recv(4096)
            if not d: return
            buf += d
        except socket.timeout:
            pass
def expect(prefix, limit):
    for l in lines(limit):
        print("agent:", l)
        if l.startswith(prefix): return l
    return None
ok = True
h = expect("hello", 180)
print("hello after %.1f s: %r" % (time.time() - t0, h)); ok &= h is not None
s.sendall(b"ping x\n")
p = expect("pong", 10); print("ping ->", p); ok &= (p == "pong x")
s.sendall(b"exec 1 uname -r\n")
got = []
for l in lines(15):
    print("agent:", l); got.append(l)
    if l.startswith("done 1"): break
ok &= any(l.startswith("o1 ") for l in got) and "done 1 0" in got
s.sendall(b"poweroff\n")
expect("bye", 10)
try: print("console tail:", open(con, errors="replace").read()[-400:].replace("\r", "").strip().splitlines()[-3:])
except Exception as e: print("no console log", e)
print("BOOT CHECK", "PASS" if ok else "FAIL")
sys.exit(0 if ok else 1)
PY
rc=$?
wait $QP 2>/dev/null || true
exit $rc
# end
