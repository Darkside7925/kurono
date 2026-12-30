import time, json, re, os
from klib import Bad
from hvmeas_core import ensure_web, collect_idle, kout, rtime, ruser, WEB
STATE = 'malpon'
BUDGET = 420


def meas_after(t):
    m = t.m
    ensure_web()
    mark = m.mark()
    m.type('k kguest start alpine\n')
    m.expect(r'@@guest tools', 300, 'the guest tools did not come', after=mark)
    m.expect(r'@@end', 20, 'kguest start did not end', after=mark)
    mark = m.mark()
    m.type('k kcmd vm stop\n')
    m.expect(r'\[vmhost\] clean shutdown', 90, 'the guest did not stop cleanly', after=mark)
    time.sleep(3)
    res = {'case': 'after', 'hyper': True, 'alpine': False}
    res['idle'] = collect_idle(m, 62)
    mark = m.mark()
    m.type('k gfxbench run\n')
    m.expect(r'\[gfxbench\] done:', 40, 'gfxbench did not finish', after=mark)
    rr = re.search(r'\[gfxbench\] done: (.*)', m.text()[mark:])
    if rr:
        res['gfxbench'] = rr.group(1).strip()
    base = 'http://10.0.2.100:%d' % WEB
    out, raw = kout(m, "k bash -c 'time (i=0; while [ $i -lt 50000 ]; do i=$((i+1)); done)'", 120, 'cpu')
    res['cpu_ms'] = rtime(out)
    out, raw = kout(m, "k bash -c 'time (i=0; while [ $i -lt 200 ]; do /system/bin/busybox true; i=$((i+1)); done)'", 180, 'fork')
    res['fork_ms'] = rtime(out)
    out, raw = kout(m, "k bash -c 'time (dd if=/dev/zero of=/home/user/hvbench bs=1M count=32 2>/dev/null; sync)'", 180, 'disk')
    res['disk_ms'] = rtime(out)
    out, raw = kout(m, "k bash -c 'time /system/bin/busybox sha256sum /home/user/hvbench'", 180, 'mem')
    res['mem_ms'] = rtime(out)
    out, raw = kout(m, "k bash -c 'time curl -s -o /dev/null %s/hvbench.bin'" % base, 180, 'net')
    res['net_ms'] = rtime(out)
    with open('/tmp/hvmeas-after.json', 'w') as f:
        json.dump(res, f, indent=1)
    if res.get('cpu_ms') is None or not res['idle'].get('hyper'):
        raise Bad('after-shutdown measurement incomplete: ' + json.dumps(res)[:500])


TESTS = {'meas_after': meas_after}
