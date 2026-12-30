#!/bin/bash
# final.sh WT - run the final list unattended in LANES lanes (2, at most 4; one while /tmp/gamehold.on
# exists), one out file per entry in runs/final, append to runs/final/RESULTS, skip entries already
# recorded for this kernel, never repeat failures, delete images of passed entries.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
WT=${1:?usage: final.sh WT [TAG]}
W=$(wt_dir "$WT"); WTN=${WT##*/}
[ -f "$W/build/kurono_base.elf" ] && [ -f "$W/build/kurono.elf" ] || die "no built kernels in $W"
HB=$(sha256sum "$W/build/kurono_base.elf" | awk '{print $1}')
HI=$(sha256sum "$W/build/kurono.elf" | awk '{print $1}')
HEADER="KERNEL $HB $HI"
FINAL=$R/final; mkdir -p "$FINAL"
JOBS=$FINAL/jobs.txt; IDX=$FINAL/.idx; LOCK=$FINAL/.claim; RLOCK=$FINAL/.results.lock
RESULTS=$FINAL/RESULTS
# keep the old list if the kernel changed
if [ -f "$RESULTS" ]; then
  old=$(head -n 1 "$RESULTS" 2>/dev/null || true)
  if [ "$old" != "$HEADER" ]; then
    mv "$RESULTS" "$RESULTS.prev.$(date +%s)"
  fi
fi
if [ ! -f "$RESULTS" ] || [ "$(head -n 1 "$RESULTS" 2>/dev/null || true)" != "$HEADER" ]; then
  printf '%s\n' "$HEADER" > "$RESULTS"
else
  # same kernel: ignore any trailing FINAL line and keep the rows
  sed -i '/^FINAL DONE /d' "$RESULTS"
fi
is_done() { awk -v n="$1" -v r="$2" 'NR>1 && $1==n && $2==r { found=1 } END { exit !found }' "$RESULTS"; }

: > "$JOBS"
add() { # NAME RUN SECS PASSREGEX CMD (CMD may use @TAG@)
  local name=$1 run=$2 secs=$3 pat=$4 cmd=$5 key="${1}_${2}"
  is_done "$name" "$run" && return 0
  printf '%s|%s|%s|%s|%s\n' "$name" "$run" "$secs" "$pat" "$cmd" >> "$JOBS"
}
tag="@TAG@"
# short important ones first
add fresh_fresh 1 3600 '^fresh: PASS all' "bash tools/datafs/fresh.sh $WTN @TAG@ fresh"
add fresh_kfs 1 3600 '^fresh: PASS all' "bash tools/datafs/fresh.sh $WTN @TAG@ kfs"
add install_nvme 1 1500 '^install: PASS all' "bash tools/datafs/install.sh $WTN nvme @TAG@"
add install_sata 1 1500 '^install: PASS all' "bash tools/datafs/install.sh $WTN sata @TAG@"
add upgrade_default 1 1500 '^upgrade: PASS all' "bash tools/datafs/upgrade.sh $WTN @TAG@"
add storeapps 1 4500 '^storeapps: PASS all' "bash tools/datafs/storeapps.sh $WTN @TAG@"
add kfslose 1 3000 '^KFSLOSE: PASS' "bash tools/datafs/kfslose.sh $WTN @TAG@"
add halfclose 1 600 '^halfclose: PASS all' "bash tools/nettest/halfclose.sh $WTN @TAG@"
add roserve 1 1500 '^roserve: PASS all' "bash tools/datafs/roserve.sh $WTN @TAG@"
add persist 1 1200 '^persist: PASS all' "bash tools/datafs/persist.sh $WTN @TAG@"
add espswap 1 3000 '^espswap: PASS all' "bash tools/datafs/espswap.sh $WTN @TAG@"
# remaining runs and rigs
add fresh_fresh 2 3600 '^fresh: PASS all' "bash tools/datafs/fresh.sh $WTN @TAG@ fresh"
add fresh_fresh 3 3600 '^fresh: PASS all' "bash tools/datafs/fresh.sh $WTN @TAG@ fresh"
add fresh_kfs 2 3600 '^fresh: PASS all' "bash tools/datafs/fresh.sh $WTN @TAG@ kfs"
add fresh_kfs 3 3600 '^fresh: PASS all' "bash tools/datafs/fresh.sh $WTN @TAG@ kfs"
add upgrade_ext4 1 1500 '^upgrade: PASS all' "UPGRADE_DATA=ext4 bash tools/datafs/upgrade.sh $WTN @TAG@"
add upgrade_ext4 2 1500 '^upgrade: PASS all' "UPGRADE_DATA=ext4 bash tools/datafs/upgrade.sh $WTN @TAG@"
add upgrade_ext4 3 1500 '^upgrade: PASS all' "UPGRADE_DATA=ext4 bash tools/datafs/upgrade.sh $WTN @TAG@"
add upgrade_none 1 1500 '^upgrade: PASS all' "UPGRADE_DATA=none bash tools/datafs/upgrade.sh $WTN @TAG@"
add badblock 1 900 '^badblock: PASS all' "bash tools/datafs/badblock.sh $WTN @TAG@"
add install4k 1 1200 '^install4k: PASS all' "bash tools/datafs/install4k.sh $WTN @TAG@"
add markertest 1 1500 '^markertest: PASS all' "bash tools/datafs/markertest.sh $WTN @TAG@"
add repairksa 1 1200 '^repairksa: PASS all' "bash tools/datafs/repairksa.sh $WTN @TAG@"
add rootmsg 1 1200 '^rootmsg: PASS all' "bash tools/datafs/rootmsg.sh $WTN @TAG@"
add restoremerge 1 2400 '^restoremerge: PASS all' "bash tools/datafs/restoremerge.sh $WTN @TAG@"
add ovram 1 1200 '^ovram: PASS all' "bash tools/datafs/ovram.sh $WTN @TAG@"
add cdsave 1 1200 '^cdsave: PASS all' "bash tools/datafs/cdsave.sh $WTN @TAG@"
add gptflush 1 900 '^gptflush: PASS all' "bash tools/datafs/gptflush.sh $WTN @TAG@"
add usbflush 1 1200 '^usbflush: PASS all' "bash tools/datafs/usbflush.sh $WTN @TAG@"
add path255 1 1800 '^path255: PASS all' "bash tools/datafs/path255.sh $WTN @TAG@"
add limtest 1 900 '^limtest: PASS all' "bash tools/datafs/limtest.sh $WTN @TAG@"
add otherfs 1 1500 '^otherfs: PASS all' "bash tools/datafs/otherfs.sh $WTN @TAG@"
add std_dv 1 3600 '^std_dv: summary pass=[0-9]+ fail=0' "bash tools/datafs/std_dv.sh $W/build/kurono_base.elf @TAG@"
add realdisk 1 2400 '^realdisk: PASS all' "bash tools/datafs/realdisk.sh $WTN @TAG@"
add migsmall 1 2400 '^migsmall: PASS all' "bash tools/datafs/migsmall.sh $WTN @TAG@"
add migcut 1 3600 '^migcut: PASS all' "SEED=1 bash tools/datafs/migcut.sh $WTN 60 @TAG@"
add migcut 2 3600 '^migcut: PASS all' "SEED=2 bash tools/datafs/migcut.sh $WTN 60 @TAG@"
add migcut 3 3600 '^migcut: PASS all' "SEED=3 bash tools/datafs/migcut.sh $WTN 60 @TAG@"
add gates 1 4800 '^GATES .*: [0-9]+ passed, 0 failed' "bash tools/datafs/gates.sh $WTN @TAG@"
add powercut 1 4800 '^POWERCUT: PASS' "bash tools/datafs/powercut.sh $WTN 10"
add ioerr_writes 1 1200 '^ioerr: PASS all' "bash tools/datafs/ioerr.sh $WTN writes @TAG@"
add ioerr_flush 1 1200 '^ioerr: PASS all' "bash tools/datafs/ioerr.sh $WTN flush @TAG@"
add ioerr_reads 1 1200 '^ioerr: PASS all' "bash tools/datafs/ioerr.sh $WTN reads @TAG@"
add ioerr_some 1 1200 '^ioerr: PASS all' "bash tools/datafs/ioerr.sh $WTN some @TAG@"
add ioerr_all 1 1200 '^ioerr: PASS all' "bash tools/datafs/ioerr.sh $WTN all @TAG@"
add ioerr_blip 1 1200 '^ioerr: PASS all' "bash tools/datafs/ioerr.sh $WTN blip @TAG@"
add ioerr_blip 2 1200 '^ioerr: PASS all' "bash tools/datafs/ioerr.sh $WTN blip @TAG@"
add ioerr_blip 3 1200 '^ioerr: PASS all' "bash tools/datafs/ioerr.sh $WTN blip @TAG@"
add ioerr_stall 1 1200 '^ioerr: PASS all' "STALL=16 bash tools/datafs/ioerr.sh $WTN stall @TAG@"
add ioerr_stall 2 1200 '^ioerr: PASS all' "STALL=20 bash tools/datafs/ioerr.sh $WTN stall @TAG@"
add ioerr_stall 3 1200 '^ioerr: PASS all' "STALL=24 bash tools/datafs/ioerr.sh $WTN stall @TAG@"
add ioerr_stall 4 1200 '^ioerr: PASS all' "STALL=40 bash tools/datafs/ioerr.sh $WTN stall @TAG@"
add cutlog 1 3600 '^CUTLOG: PASS' "SEED=1 bash tools/datafs/cutlog.sh $WTN 60 @TAG@"
add cutlog 2 3600 '^CUTLOG: PASS' "SEED=2 bash tools/datafs/cutlog.sh $WTN 60 @TAG@"
add cutlog 3 3600 '^CUTLOG: PASS' "SEED=3 bash tools/datafs/cutlog.sh $WTN 60 @TAG@"
add cutlog 4 3600 '^CUTLOG: PASS' "SEED=4 bash tools/datafs/cutlog.sh $WTN 60 @TAG@"
add cutboot 1 14400 '^cutboot20: PASS all' "bash tools/datafs/cutboot20.sh $WTN @TAG@"
add synclat 1 1500 '^synclat: PASS all' "bash tools/datafs/synclat.sh $WTN @TAG@"
add ovbig 1 4800 '^ovbig: PASS all' "bash tools/datafs/ovbig.sh $WTN @TAG@"
# setupcut and stress last
add setupcut_fresh 1 14400 '^setupcut: PASS all' "ONLY=fresh bash tools/datafs/setupcut.sh $WTN @TAG@"
add setupcut_rein 1 14400 '^setupcut: PASS all' "ONLY=rein bash tools/datafs/setupcut.sh $WTN @TAG@"
add setupcut_split 1 14400 '^setupcut: PASS all' "ONLY=split bash tools/datafs/setupcut.sh $WTN @TAG@"
add stress_mix 1 10800 '^stress: PASS all' "SECS=2400 bash tools/datafs/stress.sh $WTN mix @TAG@"
add stress_full 1 10800 '^stress: PASS all' "SECS=2400 bash tools/datafs/stress.sh $WTN full @TAG@"
add stress_mix 2 10800 '^stress: PASS all' "SECS=2400 SEED=2 bash tools/datafs/stress.sh $WTN mix @TAG@"
add stress_mix 3 10800 '^stress: PASS all' "SECS=2400 SEED=3 bash tools/datafs/stress.sh $WTN mix @TAG@"
add stress_mix 4 10800 '^stress: PASS all' "SECS=2400 SEED=4 bash tools/datafs/stress.sh $WTN mix @TAG@"
add stress_mix 5 10800 '^stress: PASS all' "SECS=2400 SEED=5 bash tools/datafs/stress.sh $WTN mix @TAG@"
add stress_big 1 10800 '^stress: PASS all' "SECS=2400 bash tools/datafs/stress.sh $WTN big @TAG@"
add stress_lowmem 1 10800 '^stress: PASS all' "SECS=2400 bash tools/datafs/stress.sh $WTN lowmem @TAG@"

# FIRST=regex: these entries go to the front
[ -n "${FIRST:-}" ] && { grep -E "$FIRST" "$JOBS"; grep -vE "$FIRST" "$JOBS"; } > "$JOBS.n" && mv "$JOBS.n" "$JOBS"
TOTAL=$(wc -l < "$JOBS")
echo "final: kernel $HB $HI, $TOTAL jobs to run in $FINAL"
if [ "$TOTAL" -eq 0 ]; then
  awk 'NR>1 { if ($3=="PASS") p++; else if ($3=="TIMEOUT") t++; else if ($3=="FAIL") f++ } END { printf "FINAL DONE pass=%d fail=%d timeout=%d\n", p+0, f+0, t+0 }' "$RESULTS" >> "$RESULTS"
  tail -n 1 "$RESULTS"; exit 0
fi
echo 0 > "$IDX"
cleanup_pass() { # PFX
  local pfx=$1
  rm -f "$pfx".img "$pfx".raw "$pfx".wlog "$pfx".vol "$pfx".base "$pfx".iso "$pfx".cut "$pfx".work "$pfx"*.img "$pfx"*.raw "$pfx"*.wlog
}
claim() {
  local n
  exec 7>"$LOCK"
  flock 7
  n=$(cat "$IDX" 2>/dev/null || echo 0)
  n=$((n + 1)); echo "$n" > "$IDX"
  flock -u 7; exec 7>&-
  [ "$n" -le "$TOTAL" ] || return 1
  echo "$n"
}
run_lane() {
  local lane=$1 idx line name run secs pat cmd TAG PFXO out st en rc status last
  while :; do
    if [ "$lane" != 0 ] && [ -e /tmp/gamehold.on ]; then
      sleep 2
      [ "$(cat "$IDX" 2>/dev/null || echo 0)" -ge "$TOTAL" ] && break
      continue
    fi
    idx=$(claim) || break
    line=$(sed -n "${idx}p" "$JOBS")
    IFS='|' read -r name run secs pat cmd <<< "$line"
    TAG="${name}_${run}"
    out="$FINAL/${name}.${run}.out"
    cmd=${cmd//@TAG@/$TAG}
    echo "[$(date -u +%H:%M:%S)] $name $run start (lane $lane)" >> "$FINAL/driver.log"
    st=$(date +%s)
    ( cd "$W" && timeout --kill-after=10 "$secs" bash -c "$cmd" ) > "$out" 2>&1
    rc=$?
    en=$(date +%s); secs_used=$((en - st))
    if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then status=TIMEOUT
    elif [ "$rc" -eq 0 ] && grep -aqE "$pat" "$out"; then status=PASS
    else status=FAIL; fi
    last=$(tail -n 1 "$out" 2>/dev/null | tr -d '\r'); [ -n "$last" ] || last="(no output)"
    ( flock 9; printf '%s %s %s %s %s\n' "$name" "$run" "$status" "$secs_used" "$last" >> "$RESULTS" ) 9>"$RLOCK"
    echo "[$(date -u +%H:%M:%S)] $name $run $status ${secs_used}s rc=$rc $last" >> "$FINAL/driver.log"
    if [ "$status" = PASS ]; then
      cleanup_pass "$R/${WTN}_${TAG}"
      cleanup_pass "$R/${WTN}_${name}_${run}"
      cleanup_pass "$R/std_dv_${TAG}"
    fi
  done
}
LANES=${LANES:-2}; [ "$LANES" -le 4 ] || LANES=4   # the vm slots are shared with the others
run_lane 0 &
if [ -e /tmp/gamehold.on ]; then
  echo "final: gamehold on, one lane" >> "$FINAL/driver.log"
else
  for ((l = 1; l < LANES; l++)); do run_lane $l & done
fi
wait
awk 'NR>1 { if ($3=="PASS") p++; else if ($3=="TIMEOUT") t++; else if ($3=="FAIL") f++ } END { printf "FINAL DONE pass=%d fail=%d timeout=%d\n", p+0, f+0, t+0 }' "$RESULTS" >> "$RESULTS"
tail -n 1 "$RESULTS"
