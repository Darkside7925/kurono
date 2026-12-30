#!/bin/busybox sh
# lklbench.sh - the ext4 shell workload, one file for every leg.
#
#   LEG=both  (default) own first, then klkl: whatever the boot mounted
#   LEG=own   Kurono's own ext4 driver, volume already mounted at the KVFS
#             fallback (boot flags: kurono.ext4test=1 kurono.ext4replay=1 runs
#             the ext4test runner, which mounts KURONO-LINUX and idles)
#   LEG=klkl  LKL's ext4 through klkl on /mnt/LINUXDATA (fetch klkl + allow)
#   LEG=linux a real Linux kernel, volume already mounted at $M
#
# Phases, timed with nsdate (CLOCK_MONOTONIC ns; busybox date +%s if missing).
# Both legs work in a pre-made /bench and read /seed (2000 x 512 B files):
#   ls        ls -l of /seed (cold lookups)
#   cat2000   2000 random seed files, one cat each
#   ddwrite   32 MB dd conv=fsync (durable)
#   ddread    the same 32 MB read cold (remount first where a cache exists)
#   create512 512 x 512 B files, one dd each
#   ls2       ls -l of them
#   rm512     rm -rf of all of it
# Prints "[lkltest] <leg>.<phase> <ns> ns (<ms> ms)" to /dev/kmsg and stdout.
# (linuxref worker)
B=busybox
[ -x /busybox ] && B=/busybox
LEG=${LEG:-both}
U=${U:-http://10.0.2.2:8099}
M=${M:-/mnt/LINUXDATA}
log(){ echo "[lkltest] $*" > /dev/kmsg 2>/dev/null; echo "[lkltest] $*"; }
now(){ ./nsdate 2>/dev/null || $B date +%s; }
el(){ d=$(( ($3 - $2) * SCALE )); case $d in -*|'') d=0;; esac
      log "$1 $d ns ($(( d / 1000000 )) ms)"; }
memfree(){ $B grep -E '^MemFree|^MemAvailable' /proc/meminfo 2>/dev/null | $B tr '\n' ' '; }

mkdir -p /tmp/lkl && cd /tmp/lkl || exit 1
[ -x ./nsdate ] || cp /nsdate ./nsdate 2>/dev/null
[ -x ./nsdate ] || $B wget -q -O nsdate "$U/nsdate" 2>/dev/null
[ -x ./e4lrw ] || cp /e4lrw ./e4lrw 2>/dev/null
[ -x ./e4lrw ] || $B wget -q -O e4lrw "$U/e4lrw" 2>/dev/null
chmod +x e4lrw 2>/dev/null
# in-process phases (no fork per file): 2000 reads, 512 creates, one process
oneph(){   # oneph TAG MODE DIR COUNT
    local out ns
    out=$(./e4lrw "$2" "$3" "$4" 2>/dev/null)
    ns=$(echo "$out" | $B awk '{print $2}')
    if [ -z "$ns" ]; then log "$1 FAIL"; return; fi
    log "$1 $ns ns ($(( ns / 1000000 )) ms) [$2 $4 in one process]"
}
# one decision for the whole run: nanoseconds, or whole seconds without nsdate
if ./nsdate > /dev/null 2>&1; then SCALE=1; else SCALE=1000000000; log "warn: no nsdate, seconds"; fi
log "begin leg=$LEG memfree: $(memfree)"

# the 32 MB dd source in RAM (KVFS on Kurono, tmpfs on Linux): 32 x 1 MB.
# NOT /dev/zero: on Kurono a /dev/zero read memsets the user buffer from ring 0
# with no SMAP window and panics the kernel (see the header).
SRC=/tmp/lkl/src32.bin
mksrc(){   # mksrc SEEDDIR
    if [ "$($B wc -c < "$SRC" 2>/dev/null || echo 0)" -lt 33000000 ]; then
        : > "$SRC"
        i=0; while [ $i -lt 32 ]; do $B cat "$1/src1m.bin" >> "$SRC"; i=$((i+1)); done
        log "src $SRC $($B ls -l "$SRC" | $B awk '{print $5}') bytes"
    fi
}

work(){   # work TAG S W RM  (S = seed dir, W = work dir; RM=1 remount before the read)
    local t=$1 S=$2 W=$3 RM=$4 i n
    [ -d "$S" ] || { log "FAIL no $S"; return 1; }
    log "== $t S=$S W=$W"
    t=$(now); $B ls -l "$S" > /dev/null; el "$1.ls" $t $(now)
    oneph "$1.read2000" read "$S" 2000
    t=$(now); i=0
    while [ $i -lt 2000 ]; do n=$(( (i * 7919) % 2000 )); $B cat "$S/f$n" > /dev/null; i=$((i+1)); done
    el "$1.cat2000" $t $(now)
    t=$(now); $B dd if="$SRC" of="$W/dd.bin" bs=1M conv=fsync 2>/dev/null; el "$1.ddwrite32M" $t $(now)
    if [ "$RM" = 1 ]; then
        $B sync; $B umount "$MNT" && $B mount -t ext4 "${LKLDEV:-/dev/sda}" "$MNT" \
            || log "FAIL remount"
    fi
    t=$(now); $B dd if="$W/dd.bin" of=/dev/null bs=1M 2>/dev/null; el "$1.ddread32M" $t $(now)
    oneph "$1.create512one" create "$W" 512
    t=$(now); i=0
    while [ $i -lt 512 ]; do $B dd if="$SRC" of="$W/f$i" bs=512 count=1 2>/dev/null; i=$((i+1)); done
    el "$1.create512" $t $(now)
    t=$(now); $B ls -l "$W" > /dev/null; el "$1.ls2" $t $(now)

    log "$1 count $($B ls -1 "$W" | $B wc -l) entries after create"
    t=$(now); i=0
    while [ $i -lt 512 ]; do $B rm -f "$W/f$i" "$W/c$i"; i=$((i+1)); done
    $B rm -f "$W/dd.bin"
    el "$1.rm1013" $t $(now)
    log "$1 left $($B ls -1 "$W" | $B wc -l) entries"
}

if [ "$LEG" = own ] || [ "$LEG" = both ]; then
    # the ext4test runner mounts the volume 3 s after boot; wait for /seed to
    # show up through the KLS ext4 fallback before timing anything
    i=0; while [ $i -lt 400 ]; do $B ls /seed >/dev/null 2>&1 && break; $B sleep 0.1; i=$((i+1)); done
    log "own volume up after $((i / 10)) ds"
    mksrc /
    work own /seed /bench 0
fi

if [ "$LEG" = klkl ] || [ "$LEG" = both ]; then
    [ -x ./klkl ] || $B wget -q -O klkl "$U/klkl"
    chmod +x klkl
    ./klkl list 2>&1 | while read l; do log "list | $l"; done
    ./klkl allow LINUXDATA 2>&1 | while read l; do log "allow | $l"; done
    ./klkl mount LINUXDATA --rw > /tmp/lkl/mnt.log 2>&1 &
    i=0; while [ $i -lt 300 ]; do [ -d "$M" ] && $B ls "$M" >/dev/null 2>&1 && break; $B sleep 0.1; i=$((i+1)); done
    log "lkl mount up after $((i / 10)) ds; memfree after mount: $(memfree)"
    mksrc "$M"
    # remount so the 32 MB read cannot come from LKL's page cache
    t=$(now); $B ls -l "$M/seed" > /dev/null; el klkl.ls $t $(now)
    oneph klkl.read2000 read "$M/seed" 2000
    t=$(now); i=0
    while [ $i -lt 2000 ]; do n=$(( (i * 7919) % 2000 )); $B cat "$M/seed/f$n" > /dev/null; i=$((i+1)); done
    el klkl.cat2000 $t $(now)
    t=$(now); $B dd if="$SRC" of="$M/bench/dd.bin" bs=1M conv=fsync 2>/dev/null; el klkl.ddwrite32M $t $(now)
    ./klkl umount LINUXDATA > /dev/null 2>&1
    i=0; while [ $i -lt 300 ]; do [ -e "$M" ] || break; $B sleep 0.1; i=$((i+1)); done
    ./klkl mount LINUXDATA --rw > /tmp/lkl/mnt2.log 2>&1 &
    i=0; while [ $i -lt 300 ]; do [ -d "$M" ] && $B ls "$M" >/dev/null 2>&1 && break; $B sleep 0.1; i=$((i+1)); done
    t=$(now); $B dd if="$M/bench/dd.bin" of=/dev/null bs=1M 2>/dev/null; el klkl.ddread32M $t $(now)
    oneph klkl.create512one create "$M/bench" 512
    t=$(now); i=0
    while [ $i -lt 512 ]; do $B dd if="$SRC" of="$M/bench/f$i" bs=512 count=1 2>/dev/null; i=$((i+1)); done
    el klkl.create512 $t $(now)
    t=$(now); $B ls -l "$M/bench" > /dev/null; el klkl.ls2 $t $(now)
    log "klkl count $($B ls -1 "$M/bench" | $B wc -l) entries after create"
    t=$(now); i=0
    while [ $i -lt 512 ]; do $B rm -f "$M/bench/f$i" "$M/bench/c$i"; i=$((i+1)); done
    $B rm -f "$M/bench/dd.bin"
    el klkl.rm1013 $t $(now)
    log "klkl left $($B ls -1 "$M/bench" | $B wc -l) entries"
    log "klkl left: $($B ls "$M/bench" | $B wc -l) entries"
    ./klkl umount LINUXDATA 2>&1 | while read l; do log "umount | $l"; done
    log "memfree after umount: $(memfree)"
fi

if [ "$LEG" = linux ]; then
    MNT=/mnt
    mksrc /mnt
    work linux /mnt/seed /mnt/bench 1
fi
log "end"
