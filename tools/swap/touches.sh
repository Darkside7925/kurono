#!/bin/bash
# touches.sh [--git | FILE...]: what a source change touches, so the smallest swap can be chosen.
# prints one line per thing to swap, "app NAME PATH", "driver NAME PATH" or "kernel - PATH", or
# "nothing". when a file cannot be placed for sure the answer is kernel. FILEs are relative to the
# tree; --git takes what differs from HEAD (with new files).
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
CXX=${CXX:-g++}
JOBS=${JOBS:-$(nproc 2>/dev/null || echo 2)}
T=$(mktemp -d) || exit 2
trap 'rm -rf "$T"' EXIT
cd "$ROOT" || exit 2
if [ "${1:-}" = "--git" ]; then
    set -- $( { git -c core.filemode=false diff --name-only HEAD; git ls-files --others --exclude-standard -- src kld; } | sort -u)
fi
[ $# -gt 0 ] || { echo nothing; exit 0; }

# the ring-3 app builds, asked from the makefile itself: name, then every source on its compile line
apps() {
    local elfs elf name
    elfs=$(cd src && make -s --no-print-directory --eval='swap-elfs: ; @echo $(foreach v,$(filter KUI_%_ELF,$(.VARIABLES)),$($(v)))' swap-elfs 2>/dev/null)
    for elf in $elfs; do
        name=$(basename "$elf" .elf); name=${name#kui_}
        [ "$name" = storetest ] && name=kuitest
        (cd src && make -n -B "$elf" 2>/dev/null) | sed -e ':a' -e '/\\$/{N;s/\\\n/ /;ba' -e '}' |
            grep -F -- "-o $elf " | tr ' ' '\n' | grep -E '\.c(pp)?$' | sed "s|^\./||; s|^|$name src/|"
    done
}
kernel_srcs() {
    (cd src && make -s --no-print-directory --eval='swap-srcs: ; @echo $(CXX_SRCS)' swap-srcs 2>/dev/null) | tr ' ' '\n' | grep . | sed 's|^\./||; s|^|src/|'
}
# files the kernel compiles only as the in-kernel twin of a ring-3 app: a change here is the app's
# (the twin inside the kernel stays old until the next kernel). not on the list: files whose code
# the kernel also calls (system_settings, settings_mod_display/linux/storage, terminal, vt).
twin() {
    case "$1" in
        src/apps/calculator.cpp|src/apps/clock.cpp|src/apps/text_editor.cpp|src/apps/editor/*|src/apps/file_manager.cpp) return 0 ;;
        src/apps/task_manager.cpp|src/apps/media_player.cpp|src/apps/media_text.cpp|src/apps/media_audio.cpp) return 0 ;;
        src/apps/denji_app.cpp|src/apps/store.cpp|src/apps/settings_kit.cpp|src/apps/kui_storetest.cpp) return 0 ;;
        src/apps/settings_mod_display.cpp|src/apps/settings_mod_linux.cpp|src/apps/settings_mod_storage.cpp) return 1 ;;
        src/apps/settings_mod_*.cpp) return 0 ;;
    esac
    return 1
}
# every file each translation unit pulls in: "tu file"
closure() {   # flags, then tus on stdin
    xargs -r -P "$JOBS" -I{} sh -c '
        '"$CXX"' -MM -MG -I src '"$1"' "{}" 2>/dev/null | tr " \\\\" "\n\n" | grep -E "\.(h|hpp|inc|c|cpp)$" |
        while read -r f; do echo "{} $(realpath -m --relative-to=. "$f")"; done'
}

apps > "$T/apps"
kernel_srcs > "$T/kernel"
if [ ! -s "$T/apps" ] || [ ! -s "$T/kernel" ]; then
    echo "kernel - build/kurono_base.elf"; echo "touches: could not read the makefile's source lists" >&2; exit 0
fi
need_closure=0
for f in "$@"; do
    case "$f" in src/*.h|src/*.hpp|src/*.inc) need_closure=1 ;; esac
done
: > "$T/appc"; : > "$T/kernc"
if [ $need_closure = 1 ]; then
    awk '{print $2}' "$T/apps" | sort -u | closure "-DKUI_BACKEND_WAYLAND" > "$T/appc"
    closure "" < "$T/kernel" > "$T/kernc"
fi

: > "$T/out"
kernel() { echo "kernel - build/kurono_base.elf" >> "$T/out"; [ -n "${1:-}" ] && echo "touches: $1" >&2; }
add_app() { local e=$1; [ "$e" = kuitest ] && e=storetest; echo "app $1 build/userprogs/kui_$e.elf" >> "$T/out"; }
add_drv() { echo "driver $1 kld/build/$1/kld-$1.elf" >> "$T/out"; }
# the kld makefile's per family source lists, continuation lines joined
sed -e ':a' -e '/\\$/{N;s/\\\n/ /;ba' -e '}' kld/Makefile 2>/dev/null |
    grep -E '^(TEST|DRVSRCS|BUILTIN|CORELIB|EXTRA[A-Z]*)_[a-z0-9_]+ *[:+]?=' > "$T/kld"

for f in "$@"; do
    f=${f#./}
    case "$f" in
        *.md|docs/*|tools/*|notes/*|NOTES*|licenses/*) continue ;;
        kld/lx_emul/*)
            echo "driver all kld/build" >> "$T/out" ;;
        kld/families/*)
            kernel "$f: driver manifests are compiled into the kernel" ;;
        kld/*)
            fams=$(awk -v f="${f#kld/}" '{ for (i = 2; i <= NF; i++) if ($i == f) { n = $1; sub(/^[A-Z]+_/, "", n); sub(/[:+=].*/, "", n); print n } }' "$T/kld" | sort -u)
            if [ -z "$fams" ]; then kernel "$f: not in any family's source list"; else
                for d in $fams; do [ -f "kld/families/$d.manifest" ] && add_drv "$d"; done
            fi ;;
        src/*)
            in_app=$( { awk -v f="$f" '$2 == f {print $1}' "$T/apps"
                        awk -v f="$f" '$2 == f {print $1}' "$T/appc" | while read -r tu; do awk -v t="$tu" '$2 == t {print $1}' "$T/apps"; done; } | sort -u)
            in_kernel=$( { grep -Fx "$f" "$T/kernel"; awk -v f="$f" '$2 == f {print $1}' "$T/kernc"; } | sort -u)
            if [ -z "$in_app" ]; then kernel; continue; fi
            bad=""
            for tu in $in_kernel; do twin "$tu" || { bad=$tu; break; }; done
            if [ -n "$bad" ]; then kernel "$f is also part of the kernel ($bad)"; continue; fi
            for a in $in_app; do add_app "$a"; done ;;
        *) kernel "$f: not a source the swap knows" ;;
    esac
done
if [ -s "$T/out" ]; then sort -u "$T/out"; else echo nothing; fi
