#!/bin/sh
S=/home/user/vmshare
SEQ=0
die() { echo "kguest: $*" >&2; exit 2; }
newid() { SEQ=$((SEQ+1)); ID="u$$-$(date +%s)-$SEQ"; }
q() { printf "'%s'" "$(printf '%s' "$1" | sed "s/'/'\\\\''/g")"; }   # single-quote one word
cleanup() { rm -f "$S/.kx-$ID.sh" "$S/.kx-$ID.o" "$S/.kx-$ID.e" "$S/.kx-$ID.rc" "$S/.kx-$ID.f" "$S/.kx-$ID.tar" 2>/dev/null; }

# run the script in $S/.kx-$ID.sh; stdout/stderr to ours; returns the guest rc
xrun() {
    secs=$1
    kcmd vm xrun "$ID" "$secs" >"$S/.kx-$ID.msg" 2>&1
    rc=$?
    [ -s "$S/.kx-$ID.o" ] && cat "$S/.kx-$ID.o"
    [ -s "$S/.kx-$ID.e" ] && cat "$S/.kx-$ID.e" >&2
    [ -s "$S/.kx-$ID.msg" ] && cat "$S/.kx-$ID.msg" >&2
    rm -f "$S/.kx-$ID.msg"
    # no stdout file at all:
    if [ ! -e "$S/.kx-$ID.o" ] && [ $rc -lt 124 ]; then
        echo "kguest: no output came back from the guest (transfer failed; is the guest disk read-only? kguest log)" >&2
        rc=125
    fi
    return $rc
}

# guest shell code in $1, cwd $2, timeout $3
run_code() {
    newid
    mkdir -p "$S" || die "cannot create $S"
    {
        [ -n "$2" ] && printf 'cd %s || exit 1\n' "$(q "$2")"
        printf '%s\n' "$1"
    } > "$S/.kx-$ID.sh" || die "cannot write $S"
    xrun "$3"; r=$?
    cleanup
    return $r
}

opts() {   # -t secs, -C dir; sets T, C, and N = words consumed
    T=600; C=""; N=0
    while [ $# -gt 0 ]; do
        case "$1" in
            -t) T=$2; shift 2; N=$((N+2)) ;;
            -C) C=$2; shift 2; N=$((N+2)) ;;
            --) N=$((N+1)); return ;;
            *) return ;;
        esac
    done
}

cmd=${1:-help}; [ $# -gt 0 ] && shift
case "$cmd" in
    start)
        wait=1; args=""
        for a in "$@"; do [ "$a" = --no-wait ] && wait=0 || args="$args $a"; done
        # a guest still shutting down: wait for it to be off first
        i=0; while kcmd vm state 2>/dev/null | head -1 | grep -q ': stopping' && [ $i -lt 40 ]; do sleep 1; i=$((i+1)); done
        kcmd vm start $args || exit 1
        [ $wait = 1 ] || exit 0
        kcmd vm wait 300 >/dev/null || { kcmd vm state >&2; exit 1; }
        kcmd vm xprep ;;
    term)   kcmd vm term new "$@" ;;   #
    stop)   kcmd vm stop ;;
    kill)   kcmd vm kill ;;
    status|state) kcmd vm state ;;
    wait)   kcmd vm wait "${1:-180}" && kcmd vm xprep ;;
    log)    kcmd vm log "${1:-4096}" ;;
    exec)
        opts "$@"; shift $N
        [ $# -gt 0 ] || die "usage: kguest exec [-t secs] [-C dir] CMD..."
        if [ $# -eq 1 ]; then code=$1
        else code=""; for a in "$@"; do code="$code $(q "$a")"; done; fi
        run_code "$code" "$C" "$T"; exit $? ;;
    sh)
        opts "$@"; shift $N
        code=$(cat) || die "no script on stdin"
        run_code "$code" "$C" "$T"; exit $? ;;
    push)
        [ $# -eq 2 ] || die "usage: kguest push <host file> <guest path>"
        [ -f "$1" ] || die "$1: not a file"
        newid; cp "$1" "$S/.kx-$ID.f" || die "cannot stage $1"
        gp=$(q "$2")
        printf 'd=$(dirname %s); mkdir -p "$d" && /usr/local/bin/kxfer get .kx-%s.f %s >/dev/null\n' "$gp" "$ID" "$gp" > "$S/.kx-$ID.sh"
        xrun 600; r=$?; cleanup
        [ $r = 0 ] && echo "pushed $1 -> guest:$2 ($(wc -c <"$1") bytes)"
        exit $r ;;
    pull)
        [ $# -eq 2 ] || die "usage: kguest pull <guest path> <host file>"
        newid
        printf '/usr/local/bin/kxfer put %s .kx-%s.f >/dev/null\n' "$(q "$1")" "$ID" > "$S/.kx-$ID.sh"
        xrun 600; r=$?
        if [ $r = 0 ]; then
            mkdir -p "$(dirname "$2")" && cp "$S/.kx-$ID.f" "$2" && echo "pulled guest:$1 -> $2 ($(wc -c <"$2") bytes)" || r=1
        fi
        cleanup; exit $r ;;
    sync)
        [ $# -eq 2 ] || die "usage: kguest sync <host dir> <guest dir>   (busybox tar: no excludes; copy a clean tree)"
        hd=$1; gd=$2
        [ -d "$hd" ] || die "$hd: not a directory"
        newid
        tar -C "$hd" -cf "$S/.kx-$ID.tar" . 2>"$S/.kx-$ID.terr" || { e=$(tail -1 "$S/.kx-$ID.terr"); rm -f "$S/.kx-$ID.terr"; cleanup; die "tar of $hd failed: $e"; }
        rm -f "$S/.kx-$ID.terr"
        g=$(q "$gd")
        cat > "$S/.kx-$ID.sh" <<EOF
set -e
st=/tmp/kx/stage-$ID; rm -rf \$st; mkdir -p \$st $g
/usr/local/bin/kxfer get .kx-$ID.tar /tmp/kx/$ID.tar >/dev/null
tar -xf /tmp/kx/$ID.tar -C \$st; rm -f /tmp/kx/$ID.tar
if command -v rsync >/dev/null; then rsync -rlc --out-format='%n' \$st/ $g/ | grep -vc '/\$' | sed 's/^/files changed: /'
else cp -a \$st/. $g/; echo "files copied (no rsync)"; fi
rm -rf \$st
EOF
        xrun 1800; r=$?; cleanup; exit $r ;;
    syncback)
        [ $# -eq 2 ] || die "usage: kguest syncback <guest dir> <host dir>"
        newid
        printf 'tar -C %s -cf /tmp/kx-%s.tar . && /usr/local/bin/kxfer put /tmp/kx-%s.tar .kx-%s.tar >/dev/null; r=$?; rm -f /tmp/kx-%s.tar; exit $r\n' "$(q "$1")" "$ID" "$ID" "$ID" "$ID" > "$S/.kx-$ID.sh"
        xrun 1800; r=$?
        if [ $r = 0 ]; then mkdir -p "$2" && tar -C "$2" -xf "$S/.kx-$ID.tar" && echo "synced guest:$1 -> $2" || r=1; fi
        cleanup; exit $r ;;
    build)
        TF=/home/user/.kurono/kbuild.tree
        GT=$(cat $TF.gt 2>/dev/null); GT=${GT:-/root/kb}   # the guest tree of the last build
        poll() {   # until the guest build ends: a progress line every 20 s; returns its rc
            while :; do
                st=$(run_code "cat $GT/kmake.rc 2>/dev/null || echo run; grep -cE '^(g\+\+|gcc|cc|nasm|ld|objcopy) ' $GT/kmake.log 2>/dev/null; grep -E '^(g\+\+|gcc|cc|nasm) ' $GT/kmake.log 2>/dev/null | tail -1 | grep -oE '[^ ]+\.(cpp|c|asm|S)( |\$)' | tail -1; grep -c ' error' $GT/kmake.log 2>/dev/null; true" "" 60) || return 125   # grep -c exits 1 on 0 matches
                rcl=$(echo "$st" | sed -n 1p); n=$(echo "$st" | sed -n 2p); cur=$(echo "$st" | sed -n 3p); ne=$(echo "$st" | sed -n 4p)
                [ "$rcl" = run ] || return "$rcl"
                echo "kguest build: running, $n compile/link steps, now ${cur:-?}${ne:+, $ne error lines}"
                sleep 20
            done
        }
        finish() {   # rc in $1: report and pull the outputs into TREE/build
            tree=$(cat $TF 2>/dev/null); efi=$(cat $TF.efi 2>/dev/null)
            if [ "$1" != 0 ]; then
                run_code "tail -15 $GT/kmake.log" "" 60 >&2
                echo "kguest build: make failed (rc $1, log guest:$GT/kmake.log). a header/Makefile change needs: kguest build clean" >&2
                return "$1"
            fi
            mkdir -p "$tree/build"
            "$0" pull $GT/build/kurono_base.elf "$tree/build/kurono_base.elf" || return 1
            if [ "$(cat $TF.iso 2>/dev/null)" = 1 ]; then
                "$0" pull $GT/build/kurono.iso "$tree/build/kurono.iso" || return 1
                echo "kguest build: iso at $tree/build/kurono.iso"
            fi
            if [ "$efi" = 1 ]; then
                "$0" pull $GT/build/boot/kurono_efi.efi "$tree/build/kurono_efi.efi" || return 1
                echo "kguest build: done. install it to try once on the next start: kos kernel install $tree/build/kurono_efi.efi"
            else
                echo "kguest build: done. boot it as a guest: kcmd vm kurono $tree/build/kurono_base.elf (asks first); kguest build --efi makes the installable image"
            fi
        }
        case "$1" in
            status) run_code "if [ -f $GT/kmake.rc ]; then echo \"finished, rc \$(cat $GT/kmake.rc)\"; elif [ -f $GT/kmake.pid ] && kill -0 \$(cat $GT/kmake.pid) 2>/dev/null; then echo \"running, \$(grep -cE '^(g\+\+|gcc|cc|nasm|ld) ' $GT/kmake.log) compile/link steps\"; else echo 'no build'; fi" "" 60; exit $? ;;
            log) run_code "tail -${2:-40} $GT/kmake.log" "" 60; exit $? ;;
            wait) poll; r=$?; finish $r; exit $? ;;
        esac
        clean=""; T=3600; efi=0; bg=0; iso=0; GT=/root/kb; intree=""
        while [ $# -gt 0 ]; do
            case "$1" in clean) clean=clean; shift ;; --efi) efi=1; shift ;; --iso) iso=1; efi=1; shift ;; --bg) bg=1; shift ;;
                         --in) intree=$2; GT=$2; shift 2 ;; -t) T=$2; shift 2 ;; *) break ;; esac
        done
        tree=${1:-$(git rev-parse --show-toplevel 2>/dev/null)}
        [ -n "$tree" ] && [ -d "$tree/src" ] || die "no kurono tree (give its path, the dir that holds src/)"
        run_code "[ -f $GT/kmake.pid ] && kill -0 \$(cat $GT/kmake.pid) 2>/dev/null && exit 3; exit 0" "" 60
        [ $? = 3 ] && die "a build is already running in the guest (kguest build status | log | wait)"
        mkdir -p /home/user/.kurono && echo "$tree" > $TF && echo $efi > $TF.efi && echo "$GT" > $TF.gt && echo $iso > $TF.iso
        echo "kguest build: packages (build-base nasm rsync)"
        # what this build needs: the efi loader wants gnu-efi, the iso grub + xorriso
        need="command -v gcc >/dev/null && command -v nasm >/dev/null && command -v rsync >/dev/null"
        [ $efi = 1 ] && need="$need && [ -f /usr/lib/crt0-efi-x86_64.o ]"
        [ $iso = 1 ] && need="$need && command -v grub-mkrescue >/dev/null && command -v xorriso >/dev/null"
        run_code "i=0; until $need; do if command -v apk >/dev/null; then apk add -q build-base nasm rsync $( [ $efi = 1 ] && echo gnu-efi-dev gnu-efi ) $( [ $iso = 1 ] && echo 'xorriso grub grub-bios mtools python3' ); else apt-get install -y -q build-essential nasm rsync $( [ $efi = 1 ] && echo gnu-efi ) $( [ $iso = 1 ] && echo 'xorriso grub-pc-bin grub-common mtools python3' ); fi > $GT-pkg.log 2>&1; i=\$((i+1)); [ \$i -ge 12 ] && { tail -3 $GT-pkg.log; break; }; sleep 5; done; mkdir -p /usr/lib/x86_64-linux-musl; [ -x /usr/local/bin/musl-gcc ] || { printf '#!/bin/sh\nexec gcc \"\$@\"\n' > /usr/local/bin/musl-gcc; chmod +x /usr/local/bin/musl-gcc; }; touch /usr/lib/x86_64-linux-musl/musl-gcc.specs; command -v gcc nasm rsync >/dev/null" "" 900 || die "the guest has no compiler: apk/apt failed for a minute (no network, or the package database stayed locked)"
        if [ -n "$intree" ]; then echo "kguest build: building guest:$GT in place (kwork save keeps it current)"; else
        echo "kguest build: copying $tree (src tools kld Alpine logo.h pciids.h) to guest:$GT"
        for d in src tools kld Alpine; do
            [ -d "$tree/$d" ] && { "$0" sync "$tree/$d" "$GT/$d" >/dev/null || exit 1; }
        done
        for f in logo.h pciids.h; do [ -f "$tree/$f" ] && "$0" push "$tree/$f" "$GT/$f" >/dev/null; done
        fi
        # the build runs detached in the guest, so a long make never hits an exec
        # timeout and two builds cannot run at once (kmake.pid)
        run_code "cat > $GT/kbuild.sh <<'KB'
cd $GT/src || { echo 99 > $GT/kmake.rc; exit 0; }
[ \"\$1\" = clean ] && rm -rf $GT/build
make -j\$(nproc) KURONO_KERNEL_BASE=0x14000000 ../build/kurono_base.elf > $GT/kmake.log 2>&1; r=\$?
if [ \$r = 0 ] && [ \"\$3\" = 1 ]; then
  make KURONO_KERNEL_BASE=0x14000000 iso >> $GT/kmake.log 2>&1; r=\$?
elif [ \$r = 0 ] && [ \"\$2\" = 1 ]; then
  [ -f /usr/lib/crt0-efi-x86_64.o ] || { apk add -q gnu-efi-dev || apt-get install -y -q gnu-efi; } >> $GT/kmake.log 2>&1
  make KURONO_KERNEL_BASE=0x14000000 ../build/boot/kurono_efi.efi >> $GT/kmake.log 2>&1; r=\$?
fi
echo \$r > $GT/kmake.rc
rm -f $GT/kmake.pid
KB
rm -f $GT/kmake.rc; : > $GT/kmake.log
setsid sh $GT/kbuild.sh '$clean' $efi $iso </dev/null >/dev/null 2>&1 &
echo \$! > $GT/kmake.pid" "" 60 || die "could not start the build in the guest"
        if [ $bg = 1 ]; then echo "kguest build: started in the guest. kguest build status | log | wait (wait pulls the result)"; exit 0; fi
        echo "kguest build: make running in the guest (log: kguest build log)"
        poll; r=$?; finish $r; exit $? ;;
    py)
        # python3 in the guest (installed on first use). kguest py -c 'code' | kguest py FILE.py [args]
        opts "$@"; shift $N
        [ $# -gt 0 ] || die "usage: kguest py [-C dir] -c 'code' | kguest py FILE.py [args]"
        pre="command -v python3 >/dev/null || { apk add -q python3 || apt-get install -y -q python3; } >/root/kg-py.log 2>&1 || { tail -3 /root/kg-py.log >&2; exit 127; }"
        if [ "$1" = -c ]; then shift; code="$pre; python3 -c $(q "$1")"; shift; for a in "$@"; do code="$code $(q "$a")"; done
        else
            [ -f "$1" ] || die "$1: no such file (on the Kurono side)"
            "$0" push "$1" "/tmp/kg-$(basename "$1")" >/dev/null || exit 1
            code="$pre; python3 /tmp/kg-$(basename "$1")"; shift; for a in "$@"; do code="$code $(q "$a")"; done
        fi
        run_code "$code" "$C" "$T"; exit $? ;;
    help|-h|--help) sed -n '2,/^S=/p' "$0" | grep '^#' | sed 's/^# \{0,1\}//' ;;
    *) die "unknown command $cmd (kguest help)" ;;
esac
