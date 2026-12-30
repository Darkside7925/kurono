#!/bin/bash
[ -n "$BASH_VERSION" ] || exec /system/bin/bash "$0" "$@"   # /bin/bash may be busybox here
# build a change to Kurono, try it in a Kurono of its own inside a window, look at it, use it, test
# it. if it breaks, it breaks in there. design: docs/workshop/DESIGN.md kwork build [-j N] [TREE]
# compile what changed;
W=/work
M=$W/.kwork
K=/home/user/.kurono/work          # state of the workshop
me=$(basename "$0")
die() { echo "kwork: $*" >&2; exit 2; }

# the process the work belongs to: claude (or opencode), else the shell somebody types in.
# the guest ends with it
session() {
    local p=$PPID last=$PPID n c
    while [ -n "$p" ] && [ "$p" -gt 1 ]; do
        c=$(cat "/proc/$p/comm" 2>/dev/null) || break
        case "$c" in claude*|opencode*|node*) echo "$p"; return ;; *sh) last=$p ;; esac
        n=$(sed -n 's/^PPid:[[:space:]]*//p' "/proc/$p/status" 2>/dev/null)
        [ "$n" = "$p" ] && break
        p=$n
    done
    echo "$last"
}
st() { kcmd vm work state 2>/dev/null | sed -n "s/^$1=//p"; }
# say PHASE DONE TOTAL TEXT: shown in the window, and written to a file for everybody else.
PH_IDLE=0; PH_BUILD=1; PH_START=2; PH_USE=3; PH_TEST=4; PH_GOOD=5; PH_BAD=6; PH_CRASH=7
say() {
    [ -n "$KWORK_QUIET" ] && return 0       # `kwork test` starts guests and tells the window itself
    [ -n "$TREE" ] || TREE=$(cat "$K/tree" 2>/dev/null)
    local names=(idle building starting running testing done failed crashed) r
    # the shell behind kcmd takes no shell signs in a command
    local t=$(printf '%s' "$4" | tr -c 'A-Za-z0-9 ._,:/%()+=-' ' ' | cut -c1-90)
    kcmd vm work say "$1" "$2" "$3" $t >/dev/null; r=$?
    { echo "phase=${names[$1]}"; echo "done=$2"; echo "total=$3"; echo "what=$4"; echo "since=$(date +%s)"; echo "tree=$TREE"
      echo "picture=$K/look.png"; } > "$K/status.new" 2>/dev/null && mv -f "$K/status.new" "$K/status"
    [ $r = 130 ] && stopped
    return 0
}
stopped() { [ -f "$K/status" ] && sed -i 's/^phase=.*/phase=stopped/; s/^what=.*/what=the owner pressed Stop/' "$K/status"; echo "kwork: the owner pressed Stop in the Workshop window. ask them before you go on; only they can press Continue." >&2; exit 130; }
job() {   # job [quiet]: this kwork is what Stop ends
    mkdir -p "$K"
    kcmd vm work job $$ "$(session)" $1 >/dev/null; [ $? = 130 ] && stopped
    return 0
}
find_tree() {   # $1: given, else the one we are in, else the last
    TREE=$1
    [ -n "$TREE" ] || TREE=$(git rev-parse --show-toplevel 2>/dev/null)
    [ -n "$TREE" ] && [ -f "$TREE/src/Makefile" ] || TREE=$(cat "$K/tree" 2>/dev/null)
    [ -n "$TREE" ] && [ -f "$TREE/src/Makefile" ] || die "no Kurono tree here (cd into one, or give its path: the folder that holds src/)"
    TREE=$(cd "$TREE" && pwd)
    mkdir -p "$K"; echo "$TREE" > "$K/tree"
}
ms() { local t=${EPOCHREALTIME/./}; echo $((t / 1000)); }
secs() { local d=$(( $(ms) - $1 )); echo "$((d / 1000)).$(( (d % 1000) / 100 )) s"; }

# the desktop comes first: a build runs at a lower priority. this busybox has no nice
low() {
    if command -v nice >/dev/null; then exec nice -n 10 "$@"
    elif command -v python3 >/dev/null; then exec python3 -I -c 'import os, sys
try: os.nice(10)
except OSError: pass
os.execvp(sys.argv[1], sys.argv[1:])' "$@"; fi
    exec "$@"
}

# requests to the guest's agent (src/virt/work_chan.h)
OP_SH=1; OP_RUN=2; OP_EV=3; OP_UI=4; OP_PUT=5; OP_GET=6
ask() {   # ask OP ARG SECS OUT: the request is in $K/req; RC = its own code. never in a pipe: it may end kwork
    local r out
    out=$(kcmd vm work do "$1" "$2" in="$K/req" ${4:+out="$4"} t="$3"); r=$?
    if [ $r != 0 ]; then
        [ $r = 5 ] && { echo "$out" >&2; crash; exit 5; }
        echo "kwork: $out" >&2; [ $r = 4 ] && dead_or_none
        [ $r = 130 ] && stopped
        exit $r
    fi
    RC=$(echo "$out" | sed -n 's/^rc=//p' | tail -1)
    return 0
}
dead_or_none() {
    local e=$(st end)
    case "$e" in ""|"kwork stop") echo "no test guest is running: kwork start" >&2; exit 4 ;; *) crash; exit 5 ;; esac
}
GLOG=/home/user/vmshare/kguest.log
BADRX='KERNEL PANIC|PANIC!|KeBugCheckEx|RAWEXC|\[usrflt\]|\[ffault\]|RUST PANIC|mmlk\] BUG|Double free|bad magic|REPAIRED'

crash() {   # the guest is gone: why, in a few lines
    local e=$(st end) elf=$(cat "$K/running.elf" 2>/dev/null)
    say $PH_CRASH 0 0 "Only in here, your Kurono goes on"
    echo "the test guest died: ${e:-no reason known}. this Kurono goes on."
    if grep -aqE 'KERNEL PANIC|KeBugCheckEx' "$GLOG" 2>/dev/null; then
        kcmd kos crash guest "$GLOG" ${elf:+-e "$elf"} > "$K/crash.txt" 2>&1
        echo "why (all of it: $K/crash.txt):"
        sed '/last log lines before it/,$d' "$K/crash.txt" | head -24 | cut -c1-170
        echo "  the last lines it logged before that:"; tail -8 "$K/crash.txt" | cut -c1-170
    else
        echo "it left no panic text. the last lines it logged:"
        tail -c 4000 "$GLOG" 2>/dev/null | tr -d '\r' | tail -12 | cut -c1-170
    fi
    echo "its whole log: $GLOG"
}

# this kernel knows the mark of a driver table and has none
lacks_table() { grep -aq 'KURONO-DRIVER-TABLE:known' "$1" 2>/dev/null && ! grep -aq 'KURONO-DRIVER-TABLE:yes' "$1"; }

do_build() {
    local jobs= t0 n
    while [ $# -gt 0 ]; do case "$1" in -j) jobs=$2; shift 2 ;; -j*) jobs=${1#-j}; shift ;; -*) die "build: unknown option $1" ;; *) break ;; esac; done
    find_tree "$1"
    job
    local B=$TREE/build
    mkdir -p "$B"
    # the table that says which driver goes with which card is made from the built drivers, which are
    # not here. the running system's own fits the drivers on this disk. without it the kernel starts
    # no wi-fi and no touchpad
    local TAB=$TREE/kld/build/kld_match_table.cpp want have
    if [ ! -s "$TAB" ]; then
        mkdir -p "$TREE/kld/build"; kcmd kld table "$TAB" >/dev/null 2>&1
        [ -s "$TAB" ] || { say $PH_BAD 0 0 "The driver table is missing"; echo "kwork: no driver table ($TAB), and this system cannot give its own (kld table). a kernel without it has no Wi-Fi and no touchpad: not built" >&2; exit 3; }
        echo "driver table: taken from the running system"
    fi
    want=$(sed -n 's/.*FLAG_LAYOUT_VERSION = \([0-9]*\).*/\1/p' "$TREE/src/kernel/kld_auto.h" | head -1)
    have=$(sed -n 's/.*kld_auto_layout_get(void) { return \(0x\)\{0,1\}\([0-9]*\)u.*/\2/p' "$TAB" | head -1)
    [ -z "$want" ] || [ "$want" = "$have" ] || { say $PH_BAD 0 0 "The driver table does not fit"; echo "kwork: the driver table has layout $have, this tree wants $want: the new kernel would refuse it and start no driver. not built" >&2; exit 3; }
    if ! command -v g++ >/dev/null || ! command -v make >/dev/null; then
        say $PH_BUILD 0 0 "Unpacking the compiler"
        kcmd devkit install >/dev/null 2>&1; hash -r
        command -v g++ >/dev/null || { say $PH_BAD 0 0 "No compiler"; echo "kwork: no compiler: DEVKIT.TAR is missing on the KURONO partition (kcmd devkit status). kbuild builds in the Linux guest instead." >&2; exit 3; }
    fi
    # two cpus stay free for the desktop
    [ -n "$jobs" ] || { jobs=$(( $(nproc) - 1 )); [ $jobs -gt 12 ] && jobs=12; [ $jobs -lt 1 ] && jobs=1; }
    t0=$(ms)
    say $PH_BUILD 0 0 "Looking for what changed"
    cd "$TREE/src" || exit 2
    # what is newer than the last good build, sorted by what it is
    local ref=$B/kwork.stamp first=0; [ -f "$ref" ] || { ref=$B/kurono_base.elf; first=1; }
    ( cd "$TREE" && { [ -f "$ref" ] && find src kld/shim kld/include kld/drivers -type f -newer "$ref" 2>/dev/null; } | grep -vE '\.(o|d|tmp|swp)$|~$' | sort ) > "$K/changed"
    n=$(wc -l < "$K/changed")
    # an object made without a header list (another build) cannot know that a header changed: those go
    if grep -qE '\.(h|hpp|inc)$' "$K/changed"; then
        find "$B" -name '*.o' ! -name '*_embed.o' ! -path "$B/setup/*" ! -path "$B/linux-*" 2>/dev/null | while read -r o; do [ -f "${o%.o}.d" ] || echo "$o"; done > "$K/nodeps"
        [ -s "$K/nodeps" ] && { echo "a header changed and $(wc -l < "$K/nodeps") objects do not know their headers: compiling those once"; xargs rm -f < "$K/nodeps"; }
    fi
    local V="KURONO_KERNEL_BASE=0x14000000 KURONO_DEPS=1"
    command -v musl-gcc >/dev/null || V="$V KUI_R3_CXX=g++"
    make -s --no-print-directory $V print-kwork 2>/dev/null | tr ' ' '\n' | grep : > "$K/programs"
    local goals="../build/kurono_base.elf $(cut -d: -f1 "$K/programs" | tr '\n' ' ')"
    # how much there is to do, for the progress
    make -n $V $goals > "$K/plan" 2>"$K/plan.err"; local pr=$?
    if [ $pr != 0 ]; then say $PH_BAD 0 0 "The build cannot start"; echo "make cannot plan the build:"; grep -E '\*\*\*|rror' "$K/plan.err" | head -5; exit 1; fi
    local total=$(grep -cE '^(nice )?(g\+\+|gcc|cc|nasm|musl-gcc|ld|objcopy) ' "$K/plan")
    ( cd "$B" && md5sum kurono_base.elf 2>/dev/null; while IFS=: read -r f d; do [ -f "$TREE/src/$f" ] && echo "$(md5sum < "$TREE/src/$f") $d"; done < "$K/programs" ) > "$K/before"
    if [ "$total" = 0 ]; then
        touch "$B/kwork.stamp"
        say $PH_GOOD 0 0 "Nothing to build"
        echo "nothing to build: everything is newer than its sources"; return 0
    fi
    [ "$n" -gt 0 ] && { echo "changed since the last build: $n files"; head -12 "$K/changed" | sed 's/^/  /'; [ "$n" -gt 12 ] && echo "  and $((n - 12)) more"; }
    say $PH_BUILD 0 "$total" "$(sed -n 1p "$K/changed" | sed 's,^src/,,')"
    ( low make -j"$jobs" $V $goals ) > "$B/kwork.log" 2>&1 &
    local mp=$! last=0 d cur
    while kill -0 $mp 2>/dev/null; do
        sleep 1
        d=$(grep -cE '^(nice )?(g\+\+|gcc|cc|nasm|musl-gcc|ld|objcopy) ' "$B/kwork.log")
        if [ "$d" != "$last" ]; then
            last=$d
            cur=$(grep -E '^(g\+\+|gcc|cc|nasm|musl-gcc) ' "$B/kwork.log" | tail -1 | grep -oE '[^ /]+\.(cpp|c|asm|S)( |$)' | head -1)
            say $PH_BUILD $((d > 0 ? d - 1 : 0)) "$total" "${cur:-linking}"
        fi
    done
    wait $mp; local r=$?
    if [ $r != 0 ]; then
        say $PH_BAD 0 0 "The build has errors"
        echo "the build failed after $(secs $t0):"
        grep -E ': (fatal )?error:|undefined reference|multiple definition|\*\*\*' "$B/kwork.log" | sort -u > "$K/errors"
        [ -s "$K/errors" ] || tail -8 "$B/kwork.log" > "$K/errors"
        head -12 "$K/errors" | cut -c1-220
        echo "all of it: $B/kwork.log"
        exit 1
    fi
    lacks_table "$B/kurono_base.elf" && { say $PH_BAD 0 0 "The kernel has no driver table"; echo "kwork: the kernel came out without its driver table, it would start no Wi-Fi and no touchpad" >&2; rm -f "$B/kwork.tested"; exit 1; }
    touch "$B/kwork.stamp"
    # what came out different
    : > "$K/new"
    [ "$(cd "$B" && md5sum kurono_base.elf)" = "$(grep ' kurono_base.elf$' "$K/before")" ] || echo "kernel - $B/kurono_base.elf" >> "$K/new"
    while IFS=: read -r f d; do
        [ -f "$TREE/src/$f" ] || continue
        [ "$(md5sum < "$TREE/src/$f") $d" = "$(grep " $d\$" "$K/before")" ] && continue
        # the names `kos swap apply` takes: an app by its launch name
        local a=$(basename "$f" .elf) k=program
        case "$a" in kui_storetest) k=app; a=kuitest ;; kui_*) k=app; a=${a#kui_} ;; esac
        echo "$k $a $B/${f#../build/}" >> "$K/new"
    done < "$K/programs"
    grep '^kld/' "$K/changed" | head -3 | while read -r f; do echo "driver-source $f (not built here: needs the linux source, make -C kld driver=NAME)"; done >> "$K/new"
    # the list `kwork apply` works from: everything new since the last apply. the first build of a tree makes
    # every app, that says nothing: there git knows what was changed
    if [ $first = 1 ]; then
        echo "first build of this tree: asking git what your change touches"
        ( cd "$TREE" && [ -f tools/swap/touches.sh ] && CXX=g++ bash tools/swap/touches.sh --git 2>/dev/null | grep -v '^nothing' ) > "$B/kwork.changed"
    else
        cut -d' ' -f1,2 "$K/new" > "$K/new.names"
        { [ -f "$B/kwork.changed" ] && grep -vFf "$K/new.names" "$B/kwork.changed"; cat "$K/new"; } > "$K/all"; cp -f "$K/all" "$B/kwork.changed"
    fi
    rm -f "$B/kwork.tested"
    local c=$(grep -cE '^(g\+\+|gcc|cc|nasm|musl-gcc) .* -c ' "$B/kwork.log")
    say $PH_GOOD 0 0 "Built in $(secs $t0)"
    echo "built in $(secs $t0): $c files compiled with $jobs jobs"
    if [ -s "$K/new" ]; then echo "new:"; sed 's/^/  /' "$K/new"; else echo "new: nothing, the results are the same as before"; fi
}

do_start() {
    local cpus=2 ram=1024 flags="" wait=1 files="" t0
    while [ $# -gt 0 ]; do
        case "$1" in
            --cpus) cpus=$2; shift 2 ;; --ram) ram=$2; shift 2 ;; --flags) flags=$2; shift 2 ;;
            --file) files="$files$2
"; shift 2 ;;
            --no-wait) wait=0; shift ;; -*) die "start: unknown option $1" ;; *) break ;;
        esac
    done
    find_tree "$1"; job
    local B=$TREE/build elf=$TREE/build/kurono_base.elf
    [ -f "$elf" ] || die "nothing built yet in $TREE: kwork build"
    t0=$(ms)
    say $PH_START 0 0 "Starting the new Kurono"
    # the disk: what this tree built, then the machine's own program files for the rest
    { printf '%s' "$files" | sed 's/=/ /'
      [ -f "$K/programs" ] && while IFS=: read -r f d; do [ -f "$TREE/src/$f" ] && ! printf '%s' "$files" | grep -q "^$d=" && echo "$d $B/${f#../build/}"; done < "$K/programs"
      # without KURONO.LOG the kernel's disk log is never ready, and what waits for it is left out
      echo "KURONO.KFS zero:32"; echo "KURONO.LOG zero:8"
      echo "* root:"; } > "$K/disk"
    local x2=""; [ "$cpus" -gt 1 ] && x2="kurono.x2apictest=2"
    echo "kurono.autologin=1 kurono.bootdebug=1 kurono.boot.nodecide=1 $x2 $flags" > "$K/cmd"
    echo "$elf" > "$K/running.elf"
    local out r
    out=$(kcmd vm work start "$elf" disk="$K/disk" cmd="$K/cmd" ram="$ram" cpus="$cpus" owner="$(session)"); r=$?
    if [ $r != 0 ]; then say $PH_BAD 0 0 "The test guest did not start"; echo "kwork: $out" >&2; [ $r = 130 ] && stopped; exit $r; fi
    [ $wait = 1 ] || { echo "$out"; return 0; }
    local s up
    while :; do
        s=$(kcmd vm work state)
        up=$(echo "$s" | sed -n 's/^up=//p')
        [ "$up" = 2 ] && break
        case "$s" in *state=off*|*state=failed*) crash; exit 5 ;; esac
        if [ $(( $(ms) - t0 )) -gt "${KWORK_START_MS:-240000}" ]; then
            say $PH_BAD 0 0 "The desktop does not come up"
            echo "no desktop after $(secs $t0). its last lines:"; tail -c 3000 "$GLOG" | tr -d '\r' | tail -10 | cut -c1-170
            exit 3
        fi
        sleep 0.5
    done
    say $PH_USE 0 0 "The new Kurono is up"
    echo "the new Kurono is up after $(secs $t0) ($(echo "$out" | tail -1)). kernel: $elf, $(date -r "$elf" '+%H:%M:%S')"
    local bad=$(grep -acE "$BADRX" "$GLOG"); [ "$bad" -gt 0 ] && echo "its log already has $bad bad lines: kwork log --bad"
    return 0
}

ui() { : > "$K/req"; ask $OP_UI 0 30 "$K/ui.txt"; }
do_look() {
    local mode=both png=$K/look.png
    while [ $# -gt 0 ]; do case "$1" in --text) mode=text ;; --picture) mode=picture ;; -*) die "look: unknown option $1" ;; *) png=$1 ;; esac; shift; done
    case "$png" in /*) ;; *) png=$PWD/$png ;; esac
    job quiet
    if [ $mode != text ]; then
        out=$(kcmd vm work snap "$png"); r=$?
        [ $r = 4 ] && dead_or_none
        [ $r = 0 ] && echo "picture: $png (1280x800, Read it)" || echo "no picture: $out"
        [ "$png" = "$K/look.png" ] || cp -f "$png" "$K/look.png" 2>/dev/null
    fi
    [ $mode = picture ] && return 0
    ui; cat "$K/ui.txt"
}

# a name from the last list to a place: the whole name first, then without case, then a part of it.
# things in the window in front win over what lies behind
place() {
    case "$1" in [0-9]*,[0-9]*) PX=${1%,*}; PY=${1#*,}; return 0 ;; esac
    [ -n "$FRESH" ] || ui
    local hits
    hits=$(W="$1" DBL="$2" awk '
        BEGIN { want = ENVIRON["W"]; lw = tolower(want) }
        /^window / { win++ ; next }
        # a double click means the icon on the desktop, a single one the dock
        /^dock/ { win = ENVIRON["DBL"] == "double" ? 3000 : 1000; next }
        /^desktop/ { win = 2000; next }
        {
            i = index($0, "\""); j = 0; for (k = length($0); k > i; k--) if (substr($0, k, 1) == "\"") { j = k; break }
            if (!i || !j) next
            s = substr($0, i + 1, j - i - 1); split(substr($0, j + 2), q, " "); ls = tolower(s)
            r = 0
            if (s == want) r = 1; else if (ls == lw) r = 2
            else { n = split(ls, part, " \\| "); for (k = 1; k <= n; k++) if (part[k] == lw) r = 3; if (!r && index(ls, lw)) r = 4 }
            if (r) print r, win + 0, ($1 == "box" ? 0 : 1), q[1], s
        }' "$K/ui.txt" | sort -n -k1,1 -k2,2 -k3,3)
    [ -n "$hits" ] || { echo "kwork: nothing on the screen is called \"$1\". what there is: kwork look --text" >&2; exit 1; }
    local best=$(echo "$hits" | head -1 | cut -d' ' -f1-3)
    if [ "$(echo "$hits" | grep -c "^$best ")" -gt 1 ]; then
        echo "kwork: more than one thing is called \"$1\", give a place instead:" >&2
        echo "$hits" | grep "^$best " | head -8 | cut -d' ' -f4- | sed 's/^/  /' >&2; exit 1
    fi
    local at=$(echo "$hits" | head -1 | cut -d' ' -f4)
    PX=${at%,*}; PY=${at#*,}
}
usage_of() {   # a key name to its usb usage; the letters of the us keyboard
    case "$1" in
        ctrl) echo 224 ;; shift) echo 225 ;; alt) echo 226 ;; super|win|cmd|meta) echo 227 ;;
        enter|return) echo 40 ;; esc|escape) echo 41 ;; backspace) echo 42 ;; tab) echo 43 ;; space) echo 44 ;;
        minus) echo 45 ;; plus|equal) echo 46 ;; capslock) echo 57 ;; print|printscreen) echo 70 ;;
        insert) echo 73 ;; home) echo 74 ;; pageup) echo 75 ;; delete|del) echo 76 ;; end) echo 77 ;; pagedown) echo 78 ;;
        right) echo 79 ;; left) echo 80 ;; down) echo 81 ;; up) echo 82 ;;
        f[1-9]|f1[0-2]) echo $((57 + ${1#f})) ;;
        [a-z]) echo $(( $(printf '%d' "'$1") - 93 )) ;;
        0) echo 39 ;; [1-9]) echo $((29 + $1)) ;;
        *) return 1 ;;
    esac
}
type_events() {   # stdin: text, stdout: key events
    awk 'BEGIN { lo = "1234567890\n\t -=[]\\;'"'"'`,./"; split("30 31 32 33 34 35 36 37 38 39 40 43 44 45 46 47 48 49 51 52 53 54 55 56", lu, " ")
                 hi = "!@#$%^&*()_+{}|:\"~<>?"; split("30 31 32 33 34 35 36 37 38 39 45 46 47 48 49 51 52 53 54 55 56", hu, " ")
                 al = "abcdefghijklmnopqrstuvwxyz"; AL = "ABCDEFGHIJKLMNOPQRSTUVWXYZ" }
         { t = (NR > 1 ? "\n" : "") $0
           for (i = 1; i <= length(t); i++) {
             c = substr(t, i, 1); s = 0; u = 0
             if (k = index(al, c)) u = k + 3; else if (k = index(AL, c)) { u = k + 3; s = 1 }
             else if (k = index(lo, c)) u = lu[k]; else if (k = index(hi, c)) { u = hu[k]; s = 1 }
             if (!u) continue
             if (s) print "k 225 1"; print "k " u " 1"; print "s 12"; print "k " u " 0"; if (s) print "k 225 0"; print "s 12" } }'
}
changed_since() {   # the text on the screen before and after: only what is different
    # an app may take a moment to open: wait for the first difference, then until it stands still
    cp -f "$K/ui.txt" "$K/ui.before"
    local k=0
    while [ $k -lt "${1:-6}" ]; do sleep 0.4; ui; cmp -s "$K/ui.before" "$K/ui.txt" || break; k=$((k + 1)); done
    k=0
    while [ $k -lt 6 ]; do cp -f "$K/ui.txt" "$K/ui.last"; sleep 0.3; ui; cmp -s "$K/ui.last" "$K/ui.txt" && break; k=$((k + 1)); done
    # busybox diff has a format of its own: lines that are in one list only
    # the dock moves over when something joins it: its places do not count
    local f
    for f in ui.before ui.txt; do sed 's/^\(  \(tile\|open\) ".*"\) .*/\1 (dock)/' "$K/$f" > "$K/$f.d"; done
    { grep -vxFf "$K/ui.before.d" "$K/ui.txt.d" | sed 's/^ */  + /'; grep -vxFf "$K/ui.txt.d" "$K/ui.before.d" | sed 's/^ */  - /'; } > "$K/ui.diff"
    if [ -s "$K/ui.diff" ]; then
        echo "on the screen now (+ new, - gone):"; head -24 "$K/ui.diff"; n=$(wc -l < "$K/ui.diff"); [ "$n" -gt 24 ] && echo "  and $((n - 24)) more: kwork look --text"; return 0
    else echo "the text on the screen did not change (kwork look for the picture)"; fi
}
do_act() {
    local v=$1; [ $# -gt 0 ] && shift
    job quiet
    case "$v" in
        click)
            [ -n "$1" ] || die "act click WHAT [right|double]"
            local b=l n=1 name=$1; case "$2" in right) b=r ;; double) n=2 ;; middle) b=m ;; "") ;; *) die "act click: $2?" ;; esac
            ui; FRESH=1; place "$1" "$2"
            say $PH_USE 0 0 "Click on $name"
            { echo "m $PX $PY"; echo "s 60"; while [ $n -gt 0 ]; do echo "b $b 1"; echo "s 40"; echo "b $b 0"; echo "s 40"; n=$((n - 1)); done; } > "$K/req"; ask $OP_EV 0 20 ""
            echo "clicked \"$name\" at $PX,$PY"; changed_since ;;
        type) ui; say $PH_USE 0 0 "Typing"; printf '%s\n' "$*" | type_events > "$K/req"; ask $OP_EV 0 120 ""; echo "typed ${#*} letters"; changed_since ;;
        key)
            [ -n "$1" ] || die "act key COMBO... (ctrl+l, alt+f4, enter, super)"
            ui; local ev="" combo part u all
            for combo in "$@"; do
                all=""
                for part in $(printf '%s' "$combo" | tr 'A-Z+' 'a-z '); do u=$(usage_of "$part") || die "act key: no key is called $part"; all="$all $u"; done
                for u in $all; do ev="${ev}k $u 1
s 12
"; done
                ev="${ev}s 40
"
                for u in $(printf '%s\n' $all | sed '1!G;h;$!d'); do ev="${ev}k $u 0
"; done
                ev="${ev}s 40
"
            done
            say $PH_USE 0 0 "Key $*"
            printf '%s' "$ev" > "$K/req"; ask $OP_EV 0 30 ""; echo "pressed $*"; changed_since ;;
        scroll) [ -n "$1" ] || die "act scroll N [WHAT] (N below 0: down)"; ui; FRESH=1; PX=640; PY=400; [ -n "$2" ] && place "$2"
            printf 'm %s %s\ns 30\nw %s\n' "$PX" "$PY" "$1" > "$K/req"; ask $OP_EV 0 30 ""; echo "scrolled $1 at $PX,$PY"; changed_since ;;
        drag) [ -n "$2" ] || die "act drag FROM TO"; ui; FRESH=1; place "$1"; local ax=$PX ay=$PY; place "$2"
            { echo "m $ax $ay"; echo "s 60"; echo "b l 1"; echo "s 60"; for i in 1 2 3 4 5 6 7 8; do echo "m $((ax + (PX - ax) * i / 8)) $((ay + (PY - ay) * i / 8))"; echo "s 25"; done; echo "b l 0"; echo "s 60"; } > "$K/req"; ask $OP_EV 0 30 ""
            echo "dragged $ax,$ay to $PX,$PY"; changed_since ;;
        open) [ -n "$1" ] || die "act open APP (terminal, files, settings, ...)"; ui; say $PH_USE 0 0 "Opening $1"; printf 'kos app launch %s' "$1" > "$K/req"; ask $OP_SH 0 20 "$K/ans"; cat "$K/ans"; changed_since 15 ;;
        run) [ -n "$1" ] || die "act run CMD"; say $PH_USE 0 0 "Running a command"; printf '%s\n' "$*" > "$K/req"; ask $OP_RUN 60 90 "$K/ans"; cat "$K/ans"; [ "$RC" = 0 ] || echo "(exit code $RC)"; [ "$RC" = 0 ] || exit 1 ;;
        sh) [ -n "$1" ] || die "act sh LINE"; printf '%s' "$*" > "$K/req"; ask $OP_SH 0 60 "$K/ans"; cat "$K/ans"; [ "$RC" = 0 ] || { echo "(status $RC)"; exit 1; } ;;
        *) die "act: click, type, key, scroll, drag, open, run or sh" ;;
    esac
}
do_log() {
    local n=40 g="" since="" bad=0
    while [ $# -gt 0 ]; do case "$1" in --grep) g=$2; shift 2 ;; --since) since=$2; shift 2 ;; --bad) bad=1; shift ;; [0-9]*) n=$1; shift ;; *) die "log: [N] [--grep TEXT] [--since SECS] [--bad]" ;; esac; done
    [ -s "$GLOG" ] || die "no log yet: kwork start"
    tr -d '\r' < "$GLOG" | RX="$BADRX" G="$g" awk -v since="$since" -v bad="$bad" '
        BEGIN { rx = ENVIRON["RX"]; g = ENVIRON["G"] }
        { t = 0; if (match($0, /^\[[0-9]+\]/)) t = substr($0, 2, RLENGTH - 2) + 0; if (t > max) max = t; line[NR] = $0; at[NR] = t ? t : max }
        END { for (i = 1; i <= NR; i++) { if (since != "" && at[i] < max - since * 1000) continue; if (bad && line[i] !~ rx) continue; if (g != "" && !index(tolower(line[i]), tolower(g))) continue; print line[i] } }' > "$K/log.out"
    local all=$(wc -l < "$K/log.out")
    tail -"$n" "$K/log.out" | cut -c1-220
    [ "$all" -gt "$n" ] && echo "(the last $n of $all lines)"
    [ "$all" = 0 ] && echo "(no such line in $GLOG)"
    return 0
}
do_stop() { kcmd vm work stop; say $PH_IDLE 0 0 ""; }
do_status() {
    kcmd vm work state | grep -E '^(state|up|uptime_ms|beat_age_ms|ram_mb|disk_mb|end|stopped_by_owner)=' | tr '\n' ' '; echo
    [ -f "$K/status" ] && grep -E '^(phase|done|total|what|tree)=' "$K/status" | tr '\n' ' ' && echo
    local t=$(cat "$K/tree" 2>/dev/null)
    [ -n "$t" ] && [ -s "$t/build/kwork.changed" ] && { echo "new since the last apply:"; sed 's/^/  /' "$t/build/kwork.changed"; }
    [ -n "$t" ] && [ -s "$t/build/kwork.tested" ] && { echo "tested:"; sed 's/^/  /' "$t/build/kwork.tested"; }
    if ls -d "$W"/*/ >/dev/null 2>&1; then trees; fi
    return 0
}
do_apply() {
    find_tree ""
    local L=$TREE/build/kwork.changed apps out r
    apps=$(sed -n 's/^\(app\|driver\) \([^ ]*\) .*/\2/p' "$L" 2>/dev/null | tr '\n' ' ')
    if [ -z "$apps" ]; then
        echo "nothing that can be swapped while Kurono runs."
        grep -q '^kernel' "$L" 2>/dev/null && echo "the kernel is new: kwork swap takes it into use without a restart, or kos kernel install $TREE/build/kurono_efi.efi tries it at the next start (make -C src ../build/boot/kurono_efi.efi)"
        exit 3
    fi
    [ -s "$TREE/build/kwork.tested" ] || { echo "kwork: this build has not passed the tests in the test guest: kwork start, kwork test, then kwork apply" >&2; exit 3; }
    job
    say $PH_USE 0 0 "May I use it for real: $apps"
    echo "asking the owner: $apps($(head -1 "$TREE/build/kwork.tested"))"
    local t0=$(ms)
    out=$(kcmd kos swap apply "$L" 2>&1); r=$?
    echo "$out"
    if [ $r = 0 ]; then
        grep -v '^\(app\|driver\) ' "$L" > "$K/left"; cp -f "$K/left" "$L"
        say $PH_GOOD 0 0 "Now in your Kurono: $apps"
        echo "in the running system after $(secs $t0). back to the old one: kos swap back NAME; kept over a restart: kos swap keep NAME"
        return 0
    fi
    case "$r$out" in 126*|*denied*|*refused*) say $PH_IDLE 0 0 "You said no, nothing was changed"; echo "the owner did not say yes. do not ask again on your own."; exit 1 ;; esac
    say $PH_BAD 0 0 "The swap did not work, the old one stays"
    exit 1
}
# the kernel itself, without a restart of the PC (src/hotswap, kos swap kernel)
do_swap() {
    case "${1:-}" in back|status|list|cancel|release) kcmd kos swap kernel "$1"; return $? ;;
        hold) shift; kcmd kos swap kernel hold $(printf '%s' "$*" | tr -c 'A-Za-z0-9 ._,:%+=-' ' '); return $? ;; esac
    find_tree "${1:-}"
    local E=$TREE/build/kurono_base.elf out r what
    [ -s "$E" ] || die "no $E yet: kwork build"
    lacks_table "$E" && { echo "kwork: this kernel has no driver table: no Wi-Fi and no touchpad. kwork build makes it with one" >&2; exit 3; }
    [ -s "$TREE/build/kwork.tested" ] && [ "$TREE/build/kwork.tested" -nt "$E" ] || { echo "kwork: this kernel has not passed the tests in the test guest: kwork start, kwork test, then kwork swap" >&2; exit 3; }
    kcmd vm work stop >/dev/null 2>&1        # a swap waits for no guest of ours
    # what the list shows for a change: --what, else the last commit, else the changed files.
    what=$KWORK_WHAT
    [ -n "$what" ] || what=$(git -C "$TREE" log -1 --format=%s 2>/dev/null)
    [ -n "$what" ] || what=$(git -C "$TREE" diff --name-only HEAD 2>/dev/null | head -4 | tr '\n' ' ')
    what=$(printf '%s' "$what" | tr -c 'A-Za-z0-9 ._,:/%()+=-' ' ' | cut -c1-110)
    job
    out=$(kcmd kos swap kernel "$E" $what 2>&1); r=$?
    echo "$out"
    case "$r$out" in
        0*waits:*) say $PH_USE 0 0 "The new kernel waits for a good moment"; return 0 ;;
        0*) say $PH_GOOD 0 0 "The new kernel takes over"
            grep -v '^kernel ' "$TREE/build/kwork.changed" > "$K/left" 2>/dev/null; cp -f "$K/left" "$TREE/build/kwork.changed"
            echo "it has 20 seconds to prove itself, else the old one comes back. you come back too, in your conversation."
            echo "it lasts until the PC is restarted. for good: kos kernel install $TREE/build/kurono_efi.efi"
            return 0 ;;
        126*|*denied*|*refused*) say $PH_IDLE 0 0 "You said no, nothing was changed"; echo "the owner did not say yes. do not ask again on your own."; exit 1 ;;
    esac
    say $PH_BAD 0 0 "The kernel was not swapped"
    exit 1
}
do_test() {
    find_tree ""
    local T=$TREE/tools/ktest/kwork_run.sh
    [ -f "$T" ] || die "this tree has no tools/ktest/kwork_run.sh"
    job
    . "$T"
}

trees() {   # what is in /work and what waits to be saved
    for d in "$W"/*/; do
        [ -d "$d" ] || continue
        n=$(basename "$d")
        if [ -f "$M/$n.stamp" ]; then
            c=$(cd "$d" && find . -path ./build -prune -o -type f -newer "$M/$n.stamp" -print | wc -l)
            echo "$n: last save $(date -r "$M/$n.stamp" '+%F %T' 2>/dev/null), $c changed files waiting"
        else echo "$n: never saved (kwork save $n)"; fi
    done
    [ -f "$M/autosave.pid" ] && kill -0 "$(cat "$M/autosave.pid")" 2>/dev/null && echo "autosave: on (pid $(cat "$M/autosave.pid"))"
}

if [ "$me" = kwork ]; then
    case "${1:-status}" in
        build) shift; do_build "$@"; exit $? ;;
        start) shift; do_start "$@"; exit $? ;;
        look) shift; do_look "$@"; exit $? ;;
        act) shift; do_act "$@"; exit $? ;;
        log) shift; do_log "$@"; exit $? ;;
        test) shift; do_test "$@"; exit $? ;;
        apply) do_apply; exit $? ;;
        swap) shift; do_swap "$@"; exit $? ;;
        try) shift; do_build "$@"; do_start; sleep 1; do_look; do_test quick; exit $? ;;
        stop) do_stop; exit $? ;;
    esac
fi

# the work area on the Linux guest's disk
name_of() {   # the /work/<name> the cwd is in
    case "$PWD/" in $W/*/*) n=${PWD#$W/}; echo "${n%%/*}" ;; *) echo "" ;; esac
}
ensure_guest() { kcmd vm wait 1 >/dev/null 2>&1 || kguest start >/dev/null || die "the Linux guest does not start (kguest status)"; }

save() {
    n=$1; [ -n "$n" ] || n=$(name_of); [ -n "$n" ] || die "which tree? (kwork save <name>, or cd into /work/<name>)"
    [ -d "$W/$n" ] || die "no $W/$n"
    ensure_guest
    mkdir -p "$M"
    cd "$W/$n" || exit 1
    touch "$M/$n.next"
    # changed files (and symlinks) since the last save; build/ never leaves the guest
    if [ -f "$M/$n.stamp" ]; then
        find . -path ./build -prune -o \( -type f -o -type l \) -newer "$M/$n.stamp" -print > "$M/$n.changed"
    else
        find . -path ./build -prune -o \( -type f -o -type l \) -print > "$M/$n.changed"
    fi
    find . -path ./build -prune -o \( -type f -o -type l \) -print | sort > "$M/$n.list.new"
    : > "$M/$n.gone"
    [ -f "$M/$n.list" ] && grep -vxFf "$M/$n.list.new" "$M/$n.list" > "$M/$n.gone"
    nc=$(wc -l < "$M/$n.changed"); ng=$(wc -l < "$M/$n.gone")
    if [ "$nc" -gt 0 ]; then
        cpio -o -H newc < "$M/$n.changed" > "$M/$n.cpio" 2>"$M/$n.cpio.err" || die "cpio failed: $(tail -1 "$M/$n.cpio.err")"
        kguest push "$M/$n.cpio" "/work/.in/$n.cpio" >/dev/null || die "could not send the changes to the guest"
        kguest exec "mkdir -p /work/$n && cd /work/$n && cpio -idmu < /work/.in/$n.cpio 2>/dev/null; r=\$?; rm -f /work/.in/$n.cpio; exit \$r" \
            || die "the guest could not unpack the changes"
        rm -f "$M/$n.cpio"
    fi
    if [ "$ng" -gt 0 ]; then
        kguest push "$M/$n.gone" "/work/.in/$n.gone" >/dev/null &&
            kguest exec "cd /work/$n && while IFS= read -r f; do rm -f -- \"\$f\"; done < /work/.in/$n.gone; rm -f /work/.in/$n.gone" || die "deletions failed"
    fi
    kguest exec "sync" >/dev/null
    mv -f "$M/$n.next" "$M/$n.stamp"; mv -f "$M/$n.list.new" "$M/$n.list"
    echo "kwork: saved $n to the guest disk ($nc changed, $ng deleted)"
}

# kbuild / ktest: the same file under two more names (/system/bin links)
#   kbuild [clean] [--iso] [--bg] [-t secs] [name]
#       save /work/<name> and build it ON the guest disk (no copy of the tree):
#       build/kurono_base.elf and the installable build/kurono_efi.efi come back
#       into /work/<name>/build; --iso also makes build/kurono.iso (grub, xorriso).
#       progress every 20 s; --bg returns at once (kguest build status|log|wait).
#   ktest [name|path/to/kurono_base.elf] [--cpus N] [--soak K] [--stress] [secs] [kernel cmdline...]
#       boot the built kernel as a guest of Kurono's own hypervisor for secs
#       (default 90) with N vcpus (default 4), keep its serial log and last screen in /work/<name>/build/
#       (ktest.log, ktest.png) and say PASS or FAIL (exit status 0/1). PASS = it
#       stayed up, all N cpus online, reached the desktop, no PANIC (and no failed selftest
#       or futex torture). --soak K boots K times and counts; --stress runs the pthread
#       futex torture (pthtest) at boot, the oracle for the smp corruption class.
#       the linux guest is stopped for it (one vm at a time).
if [ "$me" = kbuild ]; then
    args=""; n=""
    while [ $# -gt 0 ]; do
        case "$1" in clean|--iso|--bg|--efi) args="$args $1"; shift ;; -t) args="$args -t $2"; shift 2 ;; -*) die "unknown option $1" ;; *) n=$1; shift ;; esac
    done
    [ -n "$n" ] || n=$(name_of)
    [ -n "$n" ] && [ -d "$W/$n/src" ] || die "kbuild builds a /work tree: kwork new <name> <dir with src/>, then cd /work/<name>"
    save "$n" || exit 1
    exec kguest build $args --efi --in "/work/$n" "$W/$n"
fi
if [ "$me" = ktest ]; then
    elf=""; secs=90; cpus=""; soak=1; stress=0; n=""
    while [ $# -gt 0 ]; do
        case "$1" in
            --cpus) cpus=$2; shift 2 ;;
            --soak) soak=$2; shift 2 ;;
            --stress) stress=1; shift ;;
            --) shift; break ;;
            */*|*.elf) elf=$1; shift ;;
            [0-9]*) secs=$1; shift ;;
            -*) die "unknown option $1" ;;
            *) if [ -z "$elf" ] && [ -d "$W/$1" ]; then n=$1; shift; else break; fi ;;
        esac
    done
    [ -n "$elf" ] || { [ -n "$n" ] || n=$(name_of); elf=$W/$n/build/kurono_base.elf; }
    case "$elf" in /*) ;; *) elf=$PWD/$elf ;; esac
    [ -f "$elf" ] || die "no $elf (kbuild first)"
    # default 4 vcpus (SMP is what breaks), fewer on a smaller host
    [ -n "$cpus" ] || { h=$(nproc 2>/dev/null || echo 4); cpus=$(( h < 4 ? h : 4 )); [ $cpus -lt 1 ] && cpus=1; }
    extra="$*"
    # --stress: the pthread futex torture at boot (the smp corruption oracle)
    [ $stress = 1 ] && extra="kurono.autologin=1 kurono.gui.run=pthtest $extra"
    d=$(dirname "$elf"); pass=0; fail=0; i=0; failed=""
    while [ $i -lt "$soak" ]; do
        i=$((i+1))
        out=$(kcmd vm ktest "$elf" --cpus "$cpus" "$secs" $extra); r=$?
        verdict=$(echo "$out" | grep '^ktest: ' | tail -1)
        [ "$soak" -gt 1 ] && sfx="-$i" || sfx=""
        cp -f /home/user/vmshare/kguest.log "$d/ktest$sfx.log" 2>/dev/null; cp -f /home/user/vmshare/kguest.png "$d/ktest$sfx.png" 2>/dev/null
        if [ $r = 0 ]; then pass=$((pass+1)); else fail=$((fail+1)); failed="$failed $d/ktest$sfx.log"; fi
        if [ "$soak" -gt 1 ]; then echo "ktest boot $i/$soak: ${verdict:-no verdict (rc $r)}"; else echo "$out"; fi
        # a boot that panicked: where its crash is
        [ $r != 0 ] && [ "$soak" -gt 1 ] && grep -q "KeBugCheckEx: entered" "$d/ktest$sfx.log" 2>/dev/null &&
            echo "    it panicked: kos crash guest $d/ktest$sfx.log"
    done
    if [ "$soak" -gt 1 ]; then
        echo "ktest soak: $pass pass, $fail fail of $soak boots ($cpus vcpus, ${secs}s each); logs $d/ktest-N.log, screens ktest-N.png"
        [ $fail -gt 0 ] && echo "  failed boots' logs:$failed"
        [ $fail = 0 ]; exit $?
    fi
    echo "ktest: copies in $d/ktest.log and $d/ktest.png (read the png with your Read tool)"
    exit $r
fi
cmd=${1:-status}; [ $# -gt 0 ] && shift
case "$cmd" in
    name) name_of ;;
    new)
        [ -n "$1" ] || die "usage: kwork new <name> [from-dir]"
        n=$1; mkdir -p "$W/$n" "$M" || exit 1
        if [ -n "$2" ]; then
            [ -d "$2" ] || die "$2: not a directory"
            # cp, not a tar pipe: busybox tar skipped every file as "the archive" here
            cp -a "$2/." "$W/$n/" || die "copy failed"
        fi
        rm -f "$M/$n.stamp" "$M/$n.list"
        save "$n" ;;
    save) save "$1" ;;
    restore)
        [ -n "$1" ] || die "usage: kwork restore <name>"
        n=$1; ensure_guest; mkdir -p "$W/$n" "$M"
        kguest exec "test -d /work/$n" || die "no /work/$n on the guest disk (kwork list)"
        kguest exec "cd /work/$n && tar --exclude=./build -cf /work/.out-$n.tar . 2>/dev/null || tar -cf /work/.out-$n.tar \$(ls -A | grep -vx build)" >/dev/null || die "tar in the guest failed"
        kguest pull "/work/.out-$n.tar" "$M/$n.tar" >/dev/null || die "pull failed"
        kguest exec "rm -f /work/.out-$n.tar" >/dev/null
        (cd "$W/$n" && tar -xf "$M/$n.tar") || die "unpack failed"
        rm -f "$M/$n.tar"
        touch "$M/$n.stamp"; (cd "$W/$n" && find . -path ./build -prune -o \( -type f -o -type l \) -print | sort) > "$M/$n.list"
        echo "kwork: restored $W/$n from the guest disk ($(wc -l < "$M/$n.list") files)" ;;
    status) do_status ;;
    autosave)
        mkdir -p "$M"
        if [ "$1" = off ]; then [ -f "$M/autosave.pid" ] && kill "$(cat "$M/autosave.pid")" 2>/dev/null; rm -f "$M/autosave.pid"; echo "kwork: autosave off"; exit 0; fi
        s=${1:-30}
        [ -f "$M/autosave.pid" ] && kill -0 "$(cat "$M/autosave.pid")" 2>/dev/null && { echo "kwork: autosave already on"; exit 0; }
        nohup bash -c "while :; do for d in $W/*/; do n=\$(basename \"\$d\"); [ -f $M/\$n.stamp ] || continue; c=\$(cd \"\$d\" && find . -path ./build -prune -o -type f -newer $M/\$n.stamp -print | head -1); [ -n \"\$c\" ] && \"$0\" save \"\$n\" >> $M/autosave.log 2>&1; done; sleep $s; done" >/dev/null 2>&1 &
        echo $! > "$M/autosave.pid"; echo "kwork: autosave every $s s (log $M/autosave.log)" ;;
    list) ensure_guest; kguest exec 'ls -1 /work 2>/dev/null | grep -v "^\."' ;;
    help|-h|--help) sed -n '2,/^W=/p' "$0" | grep '^#' | sed 's/^# \{0,1\}//' ;;
    *) die "unknown command $cmd (kwork help)" ;;
esac
