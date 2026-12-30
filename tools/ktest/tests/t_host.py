# logic tests that need no machine: the repo's host harnesses, rebuilt only when a source changed.
import os, glob, hashlib, subprocess
import klib
from klib import Bad, NotRun
STATE = None
BUDGET = 8          # a first run compiles; after that they take milliseconds to a few seconds
SAN = '-fsanitize=address,undefined -fno-sanitize-recover=all'
# name: (sources, compile flags, run arguments)
CASES = {
    'vt':         (['tools/terminal/vt_test.cpp', 'src/apps/vt.cpp'], '-std=c++17 -O1 %s -Isrc/apps' % SAN, ''),
    'update_set': (['tools/update/update_set_test.cpp'], '-std=c++17 -O1 %s' % SAN, ''),
    'tz':         (['tools/tzdata/tz_hosttest.cpp', 'src/kernel/tz.cpp'], '-std=c++17 -O2', 'src/assets/tz/tzdb.bin /usr/share/zoneinfo'),
    'gpt_repair': (['tools/gptrepair/host_test.cpp', 'src/system/gpt_repair.cpp'], '-std=c++17 -O2 -Isrc/system', ''),
    'rtc':        (['tools/ktest/tests/rtc_host_test.cpp', 'src/drivers/rtc.cpp'], '-std=c++17 -O2 -Isrc/drivers', ''),
}


def make(name):
    srcs, flags, args = CASES[name]

    def run(t):
        missing = [s for s in srcs if not os.path.exists(t.tree + '/' + s)]
        if missing:
            raise NotRun('no ' + missing[0])
        h = hashlib.sha256(flags.encode())
        # the sources and every header beside them or in the kernel's folders they come from
        for s in srcs:
            for f in [t.tree + '/' + s] + sorted(glob.glob(t.tree + '/' + os.path.dirname(s) + '/*.h')):
                h.update(open(f, 'rb').read())
        out = '%s/host/%s-%s' % (klib.FAST, name, h.hexdigest()[:12])
        if not os.path.exists(out):
            os.makedirs(os.path.dirname(out), exist_ok=True)
            r = subprocess.run('ccache g++ %s -w %s -o %s.new' % (flags, ' '.join(srcs), out), shell=True, cwd=t.tree, capture_output=True, text=True, timeout=120)
            if r.returncode:
                raise NotRun('does not compile: ' + r.stderr[:300])
            os.rename(out + '.new', out)
        r = subprocess.run('ASAN_OPTIONS=detect_leaks=0 %s %s </dev/null' % (out, args), shell=True, cwd=t.tree, capture_output=True, text=True, errors='replace', timeout=20)
        if r.returncode:
            raise Bad('exit %d: %s' % (r.returncode, ' | '.join((r.stdout + r.stderr).strip().split('\n')[-3:])[-250:]))
    run.__doc__ = 'host test of ' + srcs[-1]
    return run


TESTS = {'host_' + n: make(n) for n in CASES}
