#!/bin/bash
# what ended a network link for good, each case in its own process on this pc (apitest_link.c).
cd "$(dirname "$0")/.." || exit 1
[ -n "$1" ] || make -j"$(nproc)" driver=apitest >/tmp/link_build.$$ 2>&1 || { tail -5 /tmp/link_build.$$; exit 1; }
rm -f /tmp/link_build.$$; bad=0
for c in close unregister star genl irq park watchdog stuck msi repeat1 repeat2; do
    out=$(timeout -s KILL 20 ./build/apitest/kld-apitest.elf link $c 2>&1); rc=$?
    line=$(echo "$out" | grep -a '\[link\]' | tail -1)
    if [ $c = star ] && [ $rc = 0 ] && ! echo "$out" | grep -qaF '<firmware says> <42> <01 02 ab ff> <end>'; then rc=1; line="[link] printk_star: FAIL $(echo "$out" | grep -a '\[star\]')"; fi
    [ $rc = 0 ] || { bad=$((bad+1)); [ -n "$line" ] || line="[link] $c: FAIL ended with rc=$rc before a verdict"; }
    echo "$line"
done
echo "REGRESS link: $([ $bad = 0 ] && echo PASS || echo "FAIL $bad")"; exit $((bad > 0))
