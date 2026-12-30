#!/bin/sh
# soak.sh [MINUTES]: alpine guest soak for the kurono vm. loops package installs
# and removals, compiles lua from source, runs python, writes + verifies files,
# and logs one line per step to /root/soak.log and the console.
MIN=${1:-30}
END=$(( $(date +%s) + MIN * 60 ))
LOG=/root/soak.log
i=0; fail=0
say() { echo "SOAK $(date +%H:%M:%S) it=$i $*" | tee -a $LOG; }
say "start, $MIN minutes"
apk add -q build-base curl python3 >/dev/null 2>&1 || { say "FAIL apk add build-base curl python3"; fail=$((fail+1)); }
while [ $(date +%s) -lt $END ]; do
  i=$((i+1))
  apk add -q jq ripgrep tmux >/dev/null 2>&1 && say "apk add ok" || { say "FAIL apk add"; fail=$((fail+1)); }
  echo '{"a":[1,2,3]}' | jq -c '.a|add' | grep -q 6 && say "jq ok" || { say "FAIL jq"; fail=$((fail+1)); }
  apk del -q jq ripgrep tmux >/dev/null 2>&1 && say "apk del ok" || { say "FAIL apk del"; fail=$((fail+1)); }
  rm -rf /root/lua && mkdir -p /root/lua && cd /root/lua
  if [ ! -f /root/lua.tgz ]; then curl -fsSL -o /root/lua.tgz https://www.lua.org/ftp/lua-5.4.7.tar.gz || { say "FAIL curl lua"; fail=$((fail+1)); }; fi
  tar xzf /root/lua.tgz && cd lua-5.4.7 && t0=$(date +%s) && make -s linux >/dev/null 2>&1 \
     && ./src/lua -e 'local s=0 for k=1,1000000 do s=s+k end print(s)' | grep -q 500000500000 \
     && say "lua build+run ok ($(( $(date +%s) - t0 ))s)" || { say "FAIL lua build"; fail=$((fail+1)); }
  cd /root
  python3 -c 'import hashlib,json; d=[hashlib.sha256(str(k).encode()).hexdigest() for k in range(200000)]; print(len(json.dumps(d)))' | grep -q . \
     && say "python ok" || { say "FAIL python"; fail=$((fail+1)); }
  dd if=/dev/urandom of=/root/blob bs=1M count=64 2>/dev/null && a=$(sha256sum /root/blob | cut -c1-16) && sync \
     && echo 3 > /proc/sys/vm/drop_caches && b=$(sha256sum /root/blob | cut -c1-16) && [ "$a" = "$b" ] \
     && say "disk 64M write/verify ok $a" || { say "FAIL disk verify"; fail=$((fail+1)); }
  say "iteration done, failures so far $fail"
done
say "END iterations=$i failures=$fail"
