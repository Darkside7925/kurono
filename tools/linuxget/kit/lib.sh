#!/bin/busybox sh
# shared helpers for the guest builder scripts: the KB: progress protocol on the
# console, a quiet command runner with a log, retries, the module resolver and
# the export of the finished files. sourced by init, build-alpine.sh and
# build-debian.sh.

KB_LOG=${KB_LOG:-/kurono/kb.log}
KB_FAILED=/kurono/kb.failed
# KB_N (number of steps) and J_* (job.conf keys) are set by init

# one whole line per call, straight to the console (the kernel parses these)
kb() { printf 'KB: %s\n' "$*" > /dev/console; }
kb_step() { kb step "$1" "$KB_N" "$2"; }
kb_need() { kb need "$1"; }
kb_info() { kb info "$*"; }
# fatal: the last log lines for whoever debugs it, then the verdict, then power off
kb_fail() {
    [ -e "$KB_FAILED" ] || {
        : > "$KB_FAILED"
        if [ -s "$KB_LOG" ]; then
            tail -n 12 "$KB_LOG" | while IFS= read -r l; do kb info "log: $l"; done
        fi
        kb fail "$*"
    }
    sync
    poweroff -f
    exit 1
}
die() { kb_fail "$*"; }

# run <what> <cmd...>: output to the log (init tails it to the console with
# kb.verbose=1); a failing command is fatal
run() {
    w=$1; shift
    echo "+ $*" >> "$KB_LOG"
    "$@" >> "$KB_LOG" 2>&1 || die "$w failed"
}
# try <cmd...>: like run but returns the status (for retry)
try() {
    echo "+ $*" >> "$KB_LOG"
    "$@" >> "$KB_LOG" 2>&1
}
# retry <what> <cmd...>: a network step, four tries with a growing pause
retry() {
    w=$1; shift
    n=1
    while :; do
        try "$@" && return 0
        [ $n -ge 4 ] && die "$w failed after $n tries"
        kb_info "$w failed, retry $n"
        sleep $((n * n * 3))
        n=$((n + 1))
    done
}

# kb_watch <total bytes> <dir> <name glob>: tell the host how much is left while
# files land in dir; kb_unwatch stops it
kb_watch() {
    kb_unwatch
    (
        last=-1
        while :; do
            sleep 2
            got=$(find "$2" -type f -name "$3" -exec stat -c %s {} + 2>/dev/null | awk '{s+=$1} END {print s+0}')
            r=$(($1 - got)); [ $r -lt 0 ] && r=0
            [ "$r" != "$last" ] && kb_need "$r"
            last=$r
        done
    ) &
    KB_WATCH_PID=$!
}
kb_unwatch() {
    if [ -n "$KB_WATCH_PID" ]; then kill "$KB_WATCH_PID" 2>/dev/null || true; wait "$KB_WATCH_PID" 2>/dev/null || true; fi
    KB_WATCH_PID=
}

# apk_need <cachedir> <apk words> -- <pkg...>: simulate "add pkg..." and add up
# the download size (S: of each package) from the indexes apk cached; prints
# KB: need and sets APK_NEED. the apk words are the whole command up to the
# applet, e.g. "apk --root /x --cache-dir /c".
apk_need() {
    cache=$1; shift
    words=
    while [ "$1" != "--" ]; do words="$words $1"; shift; done
    shift
    $words add --simulate "$@" 2>>"$KB_LOG" \
        | sed -n 's/^( *[0-9]*\/[0-9]*) Installing \([^ ]*\) (\(.*\))$/\1 \2/p' > /tmp/inst.list
    APK_NEED=$(for f in "$cache"/APKINDEX.*.tar.gz; do tar xzOf "$f" APKINDEX 2>>"$KB_LOG"; done \
        | awk 'NR == FNR { want[$1 " " $2] = 1; next }
               function fin() { if ((p " " v) in want) tot += sz; p = v = ""; sz = 0 }
               /^P:/ { p = substr($0, 3) } /^V:/ { v = substr($0, 3) } /^S:/ { sz = substr($0, 3) }
               /^$/ { fin() } END { fin(); print tot + 0 }' /tmp/inst.list -)
    [ -n "$APK_NEED" ] && kb_need "$APK_NEED"
    return 0
}

# mkmods <moddir> <outdir> <name...>: the named kernel modules and everything
# they depend on, decompressed to plain .ko (the builder kernel has no module
# decompression), with the load order in outdir/order.txt. a name with a leading
# ? may be missing (built in).
mkmods() {
    md=$1; od=$2; shift 2
    mkdir -p "$od"; : > "$od/order.txt"
    awk -v want="$*" '
        function nm(p,  n) { n = p; sub(/.*\//, "", n); sub(/\.ko.*/, "", n); gsub(/-/, "_", n); return n }
        function add(p,  n, i, a) {
            if (p in seen) return
            seen[p] = 1
            n = split(dep[p], a, " ")
            for (i = 1; i <= n; i++) add(a[i])
            print p
        }
        { k = $1; sub(/:$/, "", k); dep[k] = substr($0, length($1) + 2); by[nm(k)] = k }
        END {
            n = split(want, w, " ")
            for (i = 1; i <= n; i++) {
                nmw = w[i]; opt = 0
                if (substr(nmw, 1, 1) == "?") { opt = 1; nmw = substr(nmw, 2) }
                if (nmw in by) add(by[nmw])
                else if (!opt) { print "MISSING " nmw > "/dev/stderr"; bad = 1 }
            }
            exit bad
        }' "$md/modules.dep" > /tmp/mkmods.list || return 1
    while IFS= read -r p; do
        b=${p##*/}; n=${b%%.ko*}; n=$(echo "$n" | tr - _).ko
        case $p in
            *.gz) gunzip -c "$md/$p" > "$od/$n" ;;
            *.xz) unxz -c "$md/$p" > "$od/$n" ;;
            *.zst) return 1 ;;
            *) cp "$md/$p" "$od/$n" ;;
        esac || return 1
        echo "$n" >> "$od/order.txt"
    done < /tmp/mkmods.list
    kb_info "initramfs modules: $(tr '\n' ' ' < "$od/order.txt")"
}

# cpio_gz <dir> <out>: newc cpio of dir, root owned, gzip -9
cpio_gz() {
    ( cd "$1" && find . | cpio -o -H newc -R 0:0 2>/dev/null | gzip -9 ) > "$2"
}

# export_all <distro> <kv> <name...>: the finished files in /out leave the vm.
# job out=kxfer: kxfer put each as .kb-NAME, then .kb-MANIFEST.TXT, then
# .kb-done (ok) last. out=vdb (the qemu rig): one tar on /dev/vdb.
export_all() {
    d=$1; kv=$2; shift 2
    cd /out
    : > MANIFEST.TXT
    for f in "$@"; do
        echo "$(sha256sum "$f" | cut -d' ' -f1) $(stat -c %s "$f") $f" >> MANIFEST.TXT
    done
    {
        echo "distro=$d"
        echo "kv=$kv"
        echo "built=$(date -u +%Y-%m-%dT%H:%M:%SZ)"
    } >> MANIFEST.TXT
    echo ok > done.txt
    rx=$(cat /sys/class/net/eth0/statistics/rx_bytes 2>/dev/null)
    kb_info "downloaded $rx bytes"
    case "$J_out" in
        vdb)
            [ -b /dev/vdb ] || die "no /dev/vdb for the output"
            tar -cf /dev/vdb -C /out . || die "writing /dev/vdb failed"
            sync
            ;;
        *)
            for f in "$@"; do
                run "export $f" /kurono/kit/bin/kxfer put "/out/$f" ".kb-$f"
            done
            run "export manifest" /kurono/kit/bin/kxfer put /out/MANIFEST.TXT .kb-MANIFEST.TXT
            run "export done" /kurono/kit/bin/kxfer put /out/done.txt .kb-done
            ;;
    esac
    kb ok
}
# end
