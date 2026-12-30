#!/system/bin/sh
# kcheck FILE...: syntax-check Kurono kernel sources natively with the exact flags src/Makefile
# uses. Needs the devkit (kcmd devkit install) and a Kurono tree. Exit 0 when every file is clean.
W=-w   # errors only: the tree's existing warnings buried the real result; -W shows them
[ "$1" = -W ] && { W=""; shift; }
# --changed: every .c/.cpp under src/ that git sees modified, plus the .cpp files
# that include a modified header
if [ "$1" = --changed ]; then
    shift
    t=$(git rev-parse --show-toplevel 2>/dev/null) || { echo "kcheck: not in a git tree" >&2; exit 2; }
    set -- $(cd "$t" && { git diff --name-only HEAD -- src; git ls-files --others --exclude-standard -- src; } | sort -u | sed "s#^#$t/#")
    [ $# -gt 0 ] || { echo "kcheck: nothing changed under src/"; exit 0; }
fi
case "$1" in -*) echo "kcheck: unknown option $1" >&2; echo "usage: kcheck [-W] src/x/y.cpp ...   (-W: show warnings too)" >&2; exit 2 ;; esac
[ $# -gt 0 ] || { echo "usage: kcheck [-W] src/x/y.cpp ... | kcheck [-W] --changed   (-W: show warnings too; a header checks the files that include it)" >&2; exit 2; }
top=$(git rev-parse --show-toplevel 2>/dev/null)
[ -n "$top" ] && [ -f "$top/src/Makefile" ] || { echo "kcheck: run it inside a Kurono tree (the dir that holds src/)" >&2; exit 2; }
command -v g++ >/dev/null || { echo "kcheck: no g++ (kcmd devkit install)" >&2; exit 2; }
here=$(pwd)
rc=0
# the work list first: a header expands to up to 3 .cpp files that include it
list=""
for f in "$@"; do
    case "$f" in /*) a=$f ;; *) a=$here/$f ;; esac
    rel=${a#$top/src/}
    [ "$rel" != "$a" ] && [ -f "$top/src/$rel" ] || { echo "kcheck: $f is not a file under $top/src" >&2; rc=2; continue; }
    case "$rel" in
        *.h|*.hpp|*.inc)
            b=$(basename "$rel")
            inc=$(cd "$top/src" && grep -rlE "#include *\"([^\"]*/)?$b\"" --include=*.cpp --include=*.c . 2>/dev/null | sed 's#^\./##' | head -3)
            [ -n "$inc" ] || { echo "kcheck: no .cpp includes $rel" >&2; rc=1; continue; }
            echo "kcheck: $rel is a header, checking what includes it: $(echo $inc)"
            list="$list $inc" ;;
        *.c|*.cpp|*.cc|*.asm) list="$list $rel" ;;
        *) ;;
    esac
done
for rel in $list; do
    o=../build/${rel%.*}.o
    cmd=$(cd "$top/src" && make -n -W "$rel" KURONO_KERNEL_BASE=0x14000000 "$o" 2>/dev/null | grep -m1 -- "-c $rel")
    [ -n "$cmd" ] || { echo "kcheck: src/Makefile has no compile rule for $rel" >&2; rc=1; continue; }
    cmd=$(printf '%s' "$cmd" | sed "s# -c $rel -o [^ ]*# -fsyntax-only $W $rel#")
    if (cd "$top/src" && sh -c "$cmd"); then echo "kcheck: $rel ok"; else echo "kcheck: $rel FAILED" >&2; rc=1; fi
done
exit $rc
