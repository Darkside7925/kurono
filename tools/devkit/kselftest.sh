#!/bin/bash
# kurono-selftest: is this machine ready for development from inside Kurono?
# checks bash, the C toolchain, the linux guest channel (kguest), screenshots
# and kos, prints one line per check and a final verdict:
#   KSELFTEST: PASS 5/5 (bash toolchain guest screenshot kos)
# every line also goes to /dev/kmsg (the serial log). boot flag kurono.devtest=1
# runs it once the desktop is up. KSELFTEST_NOGUEST=1 skips the guest check.
# started by busybox sh at boot. bash is a pack file (BASH.ELF on the KURONO
# partition): a boot without one runs the rest under busybox sh and skips the
# bash check, so nothing below this line may need bash to parse.
[ -n "$BASH_VERSION" ] || [ ! -x /system/bin/bash ] || exec /system/bin/bash "$0" "$@"
P=0; N=0; FAILED=""; SKIPPED=""
say() { echo "$*"; echo "$*" > /dev/kmsg 2>/dev/null; }
check() {   # name, then a function that returns 0 on success, 2 to skip
    N=$((N+1))
    out=$("$2" 2>&1); r=$?
    if [ $r = 0 ]; then P=$((P+1)); say "KSELFTEST $1: PASS ${out:+($out)}"
    elif [ $r = 2 ]; then N=$((N-1)); SKIPPED="$SKIPPED $1"; say "KSELFTEST $1: SKIP ($out)"
    else FAILED="$FAILED $1"; say "KSELFTEST $1: FAIL ($(printf '%s' "$out" | tail -3 | tr '\n' ' '))"; fi
}
T=$(mktemp -d /tmp/kselftest.XXXXXX 2>/dev/null || { mkdir -p /tmp/kselftest.$$; echo /tmp/kselftest.$$; })
cd "$T" || exit 1

t_bash() {
    if [ -z "$BASH_VERSION" ]; then
        [ -x /system/bin/bash ] && { echo "not bash"; return 1; }
        echo "no bash (BASH.ELF missing on the KURONO partition)"; return 2
    fi
    a=$(printf 'x\ny\nz\n' | grep -c .); [ "$a" = 3 ] || { echo "pipe"; return 1; }
    echo hi > f && echo there >> f && [ "$(wc -l < f)" = 2 ] || { echo "redirect"; return 1; }
    (exit 7); [ $? = 7 ] || { echo "exit code"; return 1; }
    sleep 0.2 & pid=$!; wait $pid || { echo "background job"; return 1; }
    export KST_V=ok; [ "$(bash -c 'echo $KST_V')" = ok ] || { echo "env"; return 1; }
    mkdir -p d/e && cd d/e && [ "$(basename "$PWD")" = e ] && cd "$T" || { echo "cwd"; return 1; }
    eval 'arr=(a b c); [ ${#arr[@]} = 3 ]' || { echo "arrays"; return 1; }   # eval: busybox sh must parse this file
    set -o pipefail; false | true; [ $? = 1 ] || { echo "pipefail"; return 1; }; set +o pipefail
    echo "bash $BASH_VERSION"
}
t_toolchain() {
    if ! command -v gcc >/dev/null; then kcmd devkit install >/dev/null 2>&1; hash -r; fi
    command -v gcc >/dev/null || { echo "no gcc (DEVKIT.TAR missing on the KURONO partition)"; return 2; }
    printf '#include <stdio.h>\nint main(void){puts("hello from gcc");return 0;}\n' > h.c
    gcc -O2 -o h h.c || return 1
    [ "$(./h)" = "hello from gcc" ] || { echo "a.out output"; return 1; }
    printf 'all: m\nm: h.c\n\tgcc -o m h.c\n' > Makefile
    make -s >/dev/null || { echo "make"; return 1; }
    ./m >/dev/null || return 1
    echo "$(gcc -dumpversion), make ok"
}
t_guest() {
    [ -n "$KSELFTEST_NOGUEST" ] && { echo "KSELFTEST_NOGUEST set"; return 2; }
    command -v kguest >/dev/null || { echo "no kguest"; return 1; }
    st=$(kcmd vm state 2>&1)
    if ! kcmd vm wait 1 >/dev/null 2>&1; then
        s=$(kguest start 2>&1) || { case "$s" in *"not on the KURONO"*|*"not found"*|*"no hardware"*|*"turned off"*) echo "$s" | tail -1; return 2;; esac; echo "start: $s"; return 1; }
    fi
    o=$(kguest exec 'echo out; echo err >&2; exit 7' 2>e); r=$?
    [ $r = 7 ] || { echo "exit code $r (want 7)"; return 1; }
    [ "$o" = out ] || { echo "stdout '$o'"; return 1; }
    [ "$(cat e)" = err ] || { echo "stderr '$(cat e)'"; return 1; }
    head -c 70000 /system/bin/busybox > blob 2>/dev/null || dd if=/dev/urandom of=blob bs=1k count=70 2>/dev/null
    kguest push blob /tmp/kst.blob >/dev/null && kguest pull /tmp/kst.blob blob2 >/dev/null || { echo "push/pull"; return 1; }
    cmp -s blob blob2 || { echo "push/pull data differs"; return 1; }
    # a slow call must not hold up a second one (xrun v2 runs detached): the quick
    # exec has to come back while the slow one is still running
    t0=$(date +%s)
    ( kguest exec 'sleep 20; echo slow' > slow.o 2>&1 ) &
    sp=$!
    sleep 1
    f=$(kguest exec 'echo fast'); t1=$(date +%s)
    [ "$f" = fast ] || { echo "concurrent exec '$f'"; return 1; }
    kill -0 $sp 2>/dev/null || { echo "second exec waited for the first ($((t1 - t0)) s)"; return 1; }
    wait $sp; [ "$(cat slow.o)" = slow ] || { echo "slow exec '$(cat slow.o)'"; return 1; }
    # which guest answered (settings > linux, or kurono.vmdistro=) and its vcpus
    echo "$(kguest exec '. /etc/os-release; echo $ID $VERSION_ID $(uname -r), $(nproc) cpus'), exec+push+pull ok, concurrent ok ($((t1 - t0)) s)"
}
t_screenshot() {
    kos screenshot /home/user/.kselftest.png >/dev/null || { echo "kos screenshot failed"; return 1; }
    [ "$(head -c 4 /home/user/.kselftest.png | od -An -tx1 | tr -d ' \n')" = 89504e47 ] || { echo "not a png"; return 1; }
    echo "$(wc -c < /home/user/.kselftest.png) bytes"
    rm -f /home/user/.kselftest.png
}
t_kos() {
    kos win list >/dev/null || { echo "win list"; return 1; }
    kos ps >/dev/null || { echo "ps"; return 1; }
    kos set get ui.style >/dev/null; [ $? -le 1 ] || { echo "set get"; return 1; }
    kos nosuchcmd >/dev/null 2>&1; [ $? = 2 ] || { echo "exit status not passed through kcmd"; return 1; }
    echo "win list, ps, set get, exit codes"
}

t_tz() {
    # the real time zones, from the Linux side. TimeManager::SyncKlsZone writes /etc/localtime (a TZif
    # libc opens with no TZ), /etc/timezone (the name) and /usr/share/zoneinfo/<zone>. The manual
    # option writes a fixed-offset /etc/localtime and /etc/TZ instead. `date` is the end-to-end check:
    command -v date >/dev/null || { echo "no date"; return 2; }
    n=0; bad=""
    check1() {   # label, got, want
        n=$((n+1))
        [ "$2" = "$3" ] || bad="$bad ${1}=(got '$2' want '$3')"
    }
    check1 u "$(date -u -d @1772960340 '+%F %T %Z')" "2026-03-08 08:59:00 UTC"
    tzname=$(cat /etc/timezone 2>/dev/null)
    tzrule=$(cat /etc/TZ 2>/dev/null)
    if [ -n "$tzname" ]; then
        [ -s "/usr/share/zoneinfo/$tzname" ] || check1 "$tzname file" missing "/usr/share/zoneinfo/$tzname"
        # /etc/localtime (no TZ) and the selected zone's own file must agree
        for t in 1767225600 1772960340 1772960400 1793520000 2000000000; do
            a=$(date -d @$t '+%F %T %Z %z' 2>&1)
            b=$(TZ=$tzname date -d @$t '+%F %T %Z %z' 2>&1)
            check1 "localtime$t" "$a" "$b"
        done
        # and, for a zone this script has glibc's answers for, they must match
        while IFS='|' read -r z t want; do
            [ -n "$z" ] || continue
            [ "$z" = "$tzname" ] || continue
            check1 "$z@$t" "$(date -d @$t '+%F %T %Z %z' 2>&1)" "$want"
        done <<'EOT'
America/Denver|1772960340|2026-03-08 01:59:00 MST -0700
America/Denver|1772960400|2026-03-08 03:00:00 MDT -0600
America/Denver|1793519940|2026-11-01 01:59:00 MDT -0600
America/Denver|1793520000|2026-11-01 01:00:00 MST -0700
America/Denver|2000000000|2033-05-17 21:33:20 MDT -0600
Asia/Kathmandu|1767225600|2026-01-01 05:45:00 +0545 +0545
Asia/Kathmandu|2000000000|2033-05-18 09:18:20 +0545 +0545
Australia/Lord_Howe|1767225600|2026-01-01 11:00:00 +11 +1100
Australia/Lord_Howe|2000000000|2033-05-18 14:03:20 +1030 +1030
Pacific/Chatham|1767225600|2026-01-01 13:45:00 +1345 +1345
Pacific/Chatham|2000000000|2033-05-18 16:18:20 +1245 +1245
Europe/Dublin|1767225600|2026-01-01 00:00:00 GMT +0000
Europe/Dublin|2000000000|2033-05-18 04:33:20 IST +0100
Asia/Dhaka|1767225600|2026-01-01 06:00:00 +06 +0600
UTC|1767225600|2026-01-01 00:00:00 UTC +0000
EOT
        tzname="zone $tzname"
    elif [ -n "$tzrule" ]; then
        # manual option: /etc/localtime is a fixed offset, and /etc/TZ is the
        # same offset as a POSIX string, so both must agree.
        for t in 1767225600 1772960340 1772960400 1793520000; do
            a=$(date -d @$t '+%F %T %Z %z' 2>&1)
            b=$(TZ="$tzrule" date -d @$t '+%F %T %Z %z' 2>&1)
            check1 "localtime$t" "$a" "$b"
        done
        tzname="rule $tzrule"
    else
        check1 localtime 'no /etc/timezone or /etc/TZ' 'a zone'
    fi
    [ -z "$bad" ] || { echo "$bad"; return 1; }
    echo "$n checks, /etc/localtime == $tzname"
}

say "KSELFTEST: start ($(date))"
check bash t_bash
check toolchain t_toolchain
check tz t_tz
check guest t_guest
check screenshot t_screenshot
check kos t_kos
cd /; rm -rf "$T"
if [ $P = $N ]; then say "KSELFTEST: PASS $P/$N (bash toolchain tz guest screenshot kos)${SKIPPED:+ skipped:$SKIPPED}"; exit 0; fi
say "KSELFTEST: FAIL $P/$N passed, failed:$FAILED${SKIPPED:+ skipped:$SKIPPED}"
exit 1
