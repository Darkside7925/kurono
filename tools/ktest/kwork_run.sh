# kwork_run.sh: `kwork test`, sourced by tools/devkit/kwork.sh. the ktest tests in the workshop's guest:
# the same files under tests/, klib's machine is the guest instead of a QEMU (kmachine.py).
command -v python3 >/dev/null || { kcmd devkit install >/dev/null 2>&1; hash -r; }
command -v python3 >/dev/null || { echo "kwork: no python3: this DEVKIT.TAR is from before tools/devkit/mkpython.sh" >&2; exit 3; }
[ -f "$TREE/build/kurono_base.elf" ] || die "nothing built yet: kwork build"
[ "$1" = quick ] && set -- start files terminal
declare -f do_start say session job stopped st crash dead_or_none find_tree ms secs die > /dev/null
export KTEST_BACKEND=kurono KTEST_HOME=$K/ktest KTEST_PROOF=$K/ktest-proof KWORK="$0" KWORK_TREE="$TREE" PYTHONDONTWRITEBYTECODE=1
say $PH_TEST 0 0 "Getting the tests ready"
python3 "$TREE/tools/ktest/kwork_ktest.py" "$@"; r=$?
[ "$(st stopped_by_owner)" = 1 ] && stopped
if [ $r = 0 ]; then say $PH_GOOD 0 0 "$(sed -n 1p "$K/ktest/last" 2>/dev/null)"; else say $PH_BAD 0 0 "$(sed -n 1p "$K/ktest/last" 2>/dev/null)"; fi
exit $r
