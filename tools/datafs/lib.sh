#!/bin/bash
# lib.sh - shared helpers for the datafs QEMU rigs (sourced by the scripts). it is a small RAM tmpfs
# on the test machine). Every VM takes one of the same 5 slot locks smoke.sh uses
# ($HOME/kw/runs/.vm.lock.N).
R=$HOME/kw/runs
# /tmp is a small ram disk every worker shares: full, grub-mkrescue fails and no vm starts
export TMPDIR=$R/tmp; mkdir -p "$TMPDIR"
WTROOT=$HOME/kw/wt
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)

die() { echo "datafs-rig: $*" >&2; exit 1; }

need() {
    local t
    for t in "$@"; do
        command -v "$t" >/dev/null 2>&1 || die "missing tool: $t"
    done
}

# wt_dir NAME_OR_PATH -> absolute worktree directory
wt_dir() {
    case "$1" in
        /*) echo "$1" ;;
        *)  echo "$WTROOT/$1" ;;
    esac
}

# vm_slot_acquire: take a flock slot on fd 9; held until the script exits.
# Prints "smoke: vm slot N held" like smoke.sh does.
vm_slot_acquire() {
    local slots=${VM_SLOTS:-5} i slot=""
    [ "$slots" -le 5 ] || slots=5   # the machine has five, shared by everybody; more only gets round the limit
    mkdir -p "$R" || die "mkdir $R"
    # first come, first served: only the head of the queue looks for a free slot.
    exec 8>$HOME/kw/runs/.vm.queue; flock 8
    while [ -z "$slot" ]; do
        for i in $(seq 0 $((slots - 1))); do
            exec 9>$HOME/kw/runs/.vm.lock.$i
            if flock -n 9; then slot=$i; break; fi
            exec 9>&-
        done
        [ -n "$slot" ] || sleep 0.3
    done
    exec 8>&-
    echo "datafs-rig: vm slot $slot held"
}

# part_extent IMG NAME -> "FIRST LAST" sectors, empty when not found
part_extent() {
    local img=$1 name=$2 idx
    idx=$(sgdisk -p "$img" 2>/dev/null | awk -v n="$name" '$NF == n { print $1; exit }')
    [ -n "$idx" ] || return 0
    local first last
    first=$(sgdisk -i "$idx" "$img" | awk '/First sector/ { print $3 }')
    last=$(sgdisk -i "$idx" "$img" | awk '/Last sector/ { print $3 }')
    [ -n "$first" ] && [ -n "$last" ] && echo "$first $last"
}

# extract_part IMG NAME OUT: cut the partition's bytes out of IMG into OUT (sparse)
extract_part() {
    local img=$1 name=$2 out=$3 ext first last
    ext=$(part_extent "$img" "$name") || exit 1
    [ -n "$ext" ] || die "partition $name not found in $img"
    read -r first last <<< "$ext"
    rm -f "$out"
    dd if="$img" of="$out" bs=512 skip="$first" count=$((last - first + 1)) status=none || die "dd extract $name"
}

# fsck_image OUT TAG NAME: e2fsck -fn on an extracted volume, prints verdict lines,
# leaves the report in OUT.fsck, returns the e2fsck rc.
fsck_image() {
    local f=$1
    e2fsck -fn "$f" > "$f.fsck" 2>&1
    local rc=$?
    echo "e2fsck -fn rc=$rc"
    grep -vE '^Pass [0-9]|^e2fsck [0-9]|^$' "$f.fsck" | head -12 | sed 's/^/  /'
    return $rc
}

# fsck_part IMG NAME: extract a partition, e2fsck -fn it, keep no image behind.
# prints "e2fsck -fn <NAME> rc=<rc>".
fsck_part() {
    local img=$1 name=$2 tmp
    tmp="$R/.fsck.$$.img"
    extract_part "$img" "$name" "$tmp" || return 2
    e2fsck -fn "$tmp" > "$tmp.fsck" 2>&1
    local rc=$?
    echo "e2fsck -fn $name rc=$rc"
    if [ $rc -ne 0 ]; then
        grep -vE '^Pass [0-9]|^e2fsck [0-9]|^$' "$tmp.fsck" | head -12 | sed 's/^/  /'
    fi
    rm -f "$tmp" "$tmp.fsck"
    return $rc
}

# serve_start DIR PORTFILE [REQLOG] -> prints "PID PORT" and starts httpd.py
serve_start() {
    local dir=$1 pf=$2 reqlog=${3:-} pid port i
    rm -f "$pf"
    if [ -n "$reqlog" ]; then
        : > "$reqlog"
        python3 "$HERE/httpd.py" "$dir" "$pf" "$reqlog" >/dev/null 2>&1 &
    else
        python3 "$HERE/httpd.py" "$dir" "$pf" >/dev/null 2>&1 &
    fi
    pid=$!
    for i in $(seq 1 100); do
        [ -s "$pf" ] && break
        sleep 0.05
    done
    port=$(cat "$pf" 2>/dev/null)
    [ -n "$port" ] || { kill "$pid" 2>/dev/null; die "http server did not start"; }
    echo "$pid $port"
}

# panics LOG
# panics, and kernel calls that looked for a volume path in the ram tree ([kvfs] RAM-ONLY; the
# lines datafstest provokes on purpose do not count)
panic_count() {
    awk '/five RAM-ONLY lines follow/ { skip = 1 } /end of the RAM-ONLY lines/ { skip = 0 }
         /RAWEXC|KERNEL PANIC/ || (/\[kvfs\] RAM-ONLY/ && !skip) { n++ } END { print n + 0 }' "$1" 2>/dev/null || echo 0
}

DATA_FEATURES="none,has_journal,ext_attr,resize_inode,dir_index,filetype,extent,64bit,flex_bg,metadata_csum_seed,sparse_super,large_file,huge_file,dir_nlink,extra_isize,metadata_csum"

# mkfs_data_volume OUT MB [SEEDDIR]: host mkfs.ext4 for KURONO-DATA with the
# driver's feature set (INTERFACES.md 3), 4K blocks, 64 MiB journal under
# 128 GiB (16 MiB for small rig volumes). SEEDDIR populates the root (-d).
mkfs_data_volume() {
    local out=$1 mb=$2 seed=${3:-}
    local jopts=() sargs=()
    if [ "$mb" -ge 512 ]; then jopts=(-J size=64); elif [ "$mb" -ge 64 ]; then jopts=(-J size=16); fi
    [ -n "$seed" ] && sargs=(-d "$seed")
    rm -f "$out"
    truncate -s $((mb * 1048576)) "$out" || return 1
    mkfs.ext4 -q -F -b 4096 -i 16384 -I 256 -L KURONO-DATA "${jopts[@]}" \
        -E lazy_itable_init=0,lazy_journal_init=0 -O "$DATA_FEATURES" "${sargs[@]}" "$out"
}
