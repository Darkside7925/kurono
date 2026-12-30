#!/bin/bash
# system update end to end in qemu with ovmf: a signed set into slot a, tried and
# confirmed; refusals; power cuts after every step; a set that fails; go back.
# local server and a key made here, never the real ones.
#   qemu_test.sh [cases]     cases: install refuse cut broken back (default all)
set -u
exec </dev/null   # a background run must not touch the terminal: the group gets stopped
T=$(cd "$(dirname "$0")/../.." && pwd)
W=${W:-$HOME/kw/runs/sp09}
PORT=${PORT:-8309}
CASES=${*:-install refuse cut broken back restart}
mkdir -p "$W"; cd "$W" || exit 1
# on the shared build box hold one of the vm slots for the whole run
if [ -d $HOME/kw/runs ]; then
    s=""
    while [ -z "$s" ]; do
        for i in 0 1 2 3 4 5 6 7; do exec 9>$HOME/kw/runs/.vm.lock.$i; flock -n 9 && { s=$i; break; }; exec 9>&-; done
        [ -n "$s" ] || sleep 1
    done
fi
EFI=${EFI:-$T/build/boot/kurono_efi.efi}
[ -f "$EFI" ] && [ -f "$T/build/pack/GIT.ELF" ] || { echo "build efi and pack first"; exit 1; }
DISK=$W/disk.img; PART="$DISK@@1048576"
export MTOOLS_SKIP_CHECK=1
fails=0
ok()   { echo "PASS $1"; }
bad()  { echo "FAIL $1"; fails=$((fails+1)); }
check(){ if eval "$2"; then ok "$1"; else bad "$1"; fi; }

# key and repository
[ -f key.pem ] || openssl genpkey -algorithm ed25519 -out key.pem 2>/dev/null
PUB=$(openssl pkey -in key.pem -pubout -outform DER | tail -c 32 | od -An -v -tx1 | tr -d ' \n')
mkrepo() {   # serial loader -> states in repo/system
    local s=$1 efi=$2
    rm -rf repo; mkdir -p repo/system/$s
    cp "$efi" repo/system/$s/KURONO.EFI
    cp "$T/build/pack/GIT.ELF" repo/system/$s/GIT.ELF; printf 'x' >> repo/system/$s/GIT.ELF   # changed: downloaded
    cp "$T/build/pack/KUICLOCK.ELF" repo/system/$s/                                        # same: copied
    { printf 'KUPDATE 1\nserial %s\nversion test-%s\n' $s $s
      for f in KURONO.EFI GIT.ELF KUICLOCK.ELF; do
          printf 'file %s %s %s\n' $f $(stat -c %s repo/system/$s/$f) $(sha256sum repo/system/$s/$f | cut -d' ' -f1)
      done; } > repo/system/update.txt
    printf 'kpkg-sig-1 test %s\n' $(openssl pkeyutl -sign -inkey key.pem -rawin -in repo/system/update.txt | od -An -v -tx1 | tr -d ' \n') > repo/system/update.txt.sig
}

mkdisk() {
    rm -f "$DISK"
    PACK=$T/build/pack DEVKIT=0 PARTSZ_MB=1000 bash "$T/tools/datafs/mkdisk.sh" "$DISK" nvme old >mkdisk.log 2>&1 || { tail -5 mkdisk.log; exit 1; }
    mcopy -o -i "$PART" "$EFI" ::/EFI/BOOT/BOOTX64.EFI || exit 1
    cp /usr/share/OVMF/OVMF_VARS_4M.fd vars.fd
}

# every boot here is cut before its desktop counts, and two of those in a row start recovery:
# reset that count between cases (the broken set case keeps its own).
calm() {
    rm -f kb.bin; mcopy -n -i "$PART" ::/KBOOT.CFG kb.bin </dev/null
    python3 -c '
b = bytearray(open("kb.bin", "rb").read()); b[120:124] = bytes(4); h = 2166136261
for c in b[:508]: h = ((h ^ c) * 16777619) & 0xffffffff
b[508:512] = h.to_bytes(4, "little"); open("kb.bin", "wb").write(b)'
    mcopy -o -i "$PART" kb.bin ::/KBOOT.CFG
}
flags() { printf 'kurono.kpkg.repo=10.0.2.2:%s kurono.kpkg.key=%s %s\r\n' $PORT $PUB "$*" > KFLAGS.TXT; mcopy -o -i "$PART" KFLAGS.TXT ::/KFLAGS.TXT; }

# boot until the log matches $3 (count $4) or $2 seconds pass, then cut the power
boot() {
    local log=$W/$1.log secs=$2 rx=$3 n=${4:-1}
    rm -f "$log"
    calm
    qemu-system-x86_64 -enable-kvm -cpu host -smp 4 -m 2G \
      -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd \
      -drive if=pflash,format=raw,file=$W/vars.fd \
      -drive file="$DISK",if=none,id=nv0,format=raw -device nvme,drive=nv0,serial=kuronoupd \
      -netdev user,id=n0 -device e1000,netdev=n0 -vga std -display none \
      -serial file:"$log" >qemu.out 2>&1 9>&- &
    local qp=$!
    for i in $(seq 1 $secs); do
        sleep 1
        kill -0 $qp 2>/dev/null || break
        [ "$(grep -ac "$rx" "$log" 2>/dev/null)" -ge $n ] && break
    done
    sleep 2; kill -9 $qp 2>/dev/null; wait $qp 2>/dev/null
}
has()  { grep -aq "$2" "$W/$1.log"; }
kboot() {    # field: current previous trial
    rm -f kb.bin; mcopy -n -i "$PART" ::/KBOOT.CFG kb.bin </dev/null
    local off; case $1 in trial) off=52;; current) off=84;; previous) off=128;; esac
    dd if=kb.bin bs=1 skip=$off count=32 2>/dev/null | tr -d '\0'
}
onpart() { mdir -i "$PART" "::/$1" >/dev/null 2>&1; }

python3 "$T/tools/kpkg/test/mirror.py" "$W/repo" --port $PORT --log "$W/mirror.log" >mirror.out 2>&1 9>&- &
MP=$!
trap 'kill $MP 2>/dev/null' EXIT

mkdisk
mkrepo 7 "$EFI"
for c in $CASES; do
case $c in
install)
    flags kurono.sysupdate.run=install
    boot install 240 "desktop confirmed"
    check "set staged"                 "has install 'installed, restart to use version test-7'"
    check "unchanged file copied"      "has install 'copying KUICLOCK.ELF'"
    check "changed file downloaded"    "has install 'downloading GIT.ELF'"
    check "loader started slot a"      "has install 'starting slot KSLOTA.EFI'"
    check "slot boot reads its files"  "has install 'first: GIT     EL1'"
    check "slot confirmed"             "[ \"$(kboot current)\" = KSLOTA.EFI ] && [ \"$(kboot previous)\" = EMBEDDED ] && [ -z \"$(kboot trial)\" ]"
    check "old set untouched"          "onpart GIT.ELF && onpart GIT.EL1 && onpart KSLOTA.EFI" ;;
refuse)
    mkrepo 5 "$EFI"; flags kurono.sysupdate.run=install
    boot older 120 "test op finished"
    check "older refused"              "has older 'not newer than the running one'"
    mkrepo 9 "$EFI"; sed -i 's/version test-9/version evil/' repo/system/update.txt
    boot forged 120 "test op finished"
    check "bad signature refused"      "has forged 'not signed by us'"
    mkrepo 9 "$EFI"; printf 'y' | dd of=repo/system/9/KURONO.EFI bs=1 seek=4096 conv=notrunc 2>/dev/null
    boot tamper 180 "test op finished"
    check "tampered payload refused"   "has tamper 'does not match the signed list'"
    check "nothing to try after it"    "[ -z \"$(kboot trial)\" ] && [ \"$(kboot current)\" = KSLOTA.EFI ]"
    check "a failed update keeps go back" "[ \"$(kboot previous)\" = EMBEDDED ] && ! onpart KSLOTN.EFI" ;;
cut)
    mkrepo 9 "$EFI"
    for n in 1 2 3 4 5 6; do
        flags kurono.sysupdate.run=install kurono.sysupdate.pause=$n
        boot cut$n 180 "paused for a power cut"
        check "cut after step $n: old set still default" \
            "has cut$n 'paused for a power cut' && [ \"$(kboot current)\" = KSLOTA.EFI ] && [ -z \"$(kboot trial)\" ]"
    done
    flags kurono.sysupdate.run=install kurono.sysupdate.pause=7
    boot cut7 180 "paused for a power cut"
    check "cut after step 7: trial is set"  "[ \"$(kboot trial)\" = KSLOTB.EFI ] && [ \"$(kboot current)\" = KSLOTA.EFI ]"
    flags
    boot cut8 180 "desktop confirmed"
    check "the new set then boots"      "has cut8 'starting slot KSLOTB.EFI' && [ \"$(kboot current)\" = KSLOTB.EFI ]" ;;
broken)
    [ -f "$W/broken.efi" ] || { echo "SKIP broken (no broken.efi)"; continue; }
    mkrepo 11 "$W/broken.efi"; flags kurono.sysupdate.run=install
    was=$(kboot current)
    boot broken 240 "desktop confirmed"
    check "broken set was tried"        "has broken 'never reaches its desktop'"
    check "goes back by itself"         "[ \"$(kboot current)\" = $was ] && [ -z \"$(kboot trial)\" ]" ;;
restart)
    flags kurono.sysupdate.run=restart
    boot restart 200 "test restart" 3
    check "three quick restarts, no recovery" "[ $(grep -ac 'test restart' $W/restart.log) -ge 3 ] && ! grep -aq 'Kurono Recovery, reason' $W/restart.log" ;;
back)
    want=$(kboot previous); was=$(kboot current); flags kurono.sysupdate.run=back
    boot back 90 "the previous version starts after a restart"
    check "go back swaps"               "[ \"$(kboot current)\" = $want ] && [ \"$(kboot previous)\" = $was ]"
    flags
    boot back2 180 "desktop confirmed"
    check "previous version boots"      "has back2 'desktop confirmed' && [ \"$(kboot current)\" = $want ]" ;;
esac
done
echo "failed: $fails"
[ $fails = 0 ] && rm -f "$DISK" vars.fd
rm -rf repo
exit $((fails != 0))
