#!/bin/bash
# gptflush.sh WT [TAG] - the first flush of write_gpt fails (blkdebug state machine): the install
# stops with "writing the gpt header failed" or "did not confirm", and the primary partition table
# bytes (lba 0..33) are unchanged.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
WT=${1:?usage: gptflush.sh WT [TAG]}; TAG=${2:-gptflush}; W=$(wt_dir "$WT"); P=$R/${WT}_${TAG}; FAILS=0
check() { if [ "$2" -eq 0 ]; then echo "gptflush: PASS $1"; else echo "gptflush: FAIL $1"; FAILS=$((FAILS + 1)); fi; }
need qemu-system-x86_64 grub-mkrescue truncate dd python3
rm -rf "$P".*; mkdir -p "$P"
truncate -s 2G "$P.img"; l=$(losetup --find --show "$P.img"); sgdisk -o "$l" > /dev/null; losetup -d "$l"
dd if="$P.img" of="$P.before" bs=512 count=34 status=none
KERNEL="$W/build/kurono.elf" QMP=1 STOP_RX='writing the gpt header failed|did not confirm|\[setup\] page error' STOP_GRACE=3 \
  bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_inst" "$P.img" 120 \
  "kurono.installer=1 kurono.installer.auto=1 kurono.setup.linux=none kurono.setup.download=0" > "$P.boot" 2>&1 &
bp=$!
for i in $(seq 1 1200); do [ -S "$R/${WT}_${TAG}_inst.mon.qmp" ] && break; sleep 0.5; done
python3 - "$R/${WT}_${TAG}_inst.mon.qmp" <<'PY'
import socket, json, sys, time
s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); f = s.makefile('rw'); f.readline()
def cmd(c, **a):
    f.write(json.dumps({"execute": c, **({"arguments": a} if a else {})}) + "\n"); f.flush()
    while True:
        r = json.loads(f.readline())
        if "return" in r or "error" in r: return r
cmd("qmp_capabilities")
rules = [
  {"event": "flush_to_disk", "state": 1, "new_state": 2},
]
inj = [{"event": "flush_to_disk", "state": 2, "errno": 5}]
r = cmd("blockdev-add", driver="blkdebug", **{"node-name": "bad", "image": "d0", "inject-error": inj, "set-state": rules})
print("add", r)
r = cmd("blockdev-reopen", options=[{"driver": "raw", "node-name": "nv0", "file": "bad"}])
print("reopen", r)
PY
wait $bp 2>/dev/null
L="$R/${WT}_${TAG}_inst.log"
grep -aE '\[installer\]|\[setup\]|overlay|blkdebug|gpt' "$L" | tr -d '\0' | tail -25
grep -aqE 'writing the gpt header failed|did not confirm' "$L"; check "install stopped on the failed gpt flush" $?
[ "$(panic_count "$L")" = 0 ]; check "no panic" $?
dd if="$P.img" of="$P.after" bs=512 count=34 status=none
cmp -s "$P.before" "$P.after"; check "primary partition table bytes are identical" $?
[ -n "${KEEP:-}" ] || rm -rf "$P.img" "$P.before" "$P.after" "$P".img.* "$P".*
[ $FAILS = 0 ] && echo "gptflush: PASS all ($WT $TAG)" || echo "gptflush: FAIL $FAILS check(s) ($WT $TAG)"
[ $FAILS = 0 ]
