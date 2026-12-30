import json, re, time
from klib import Bad
STATE = 'hvalp'
BUDGET = 240


def exits(m, mark):
    m.type('k kcmd vm exits\n')
    m.expect(r'@@logged', 15, 'vm exits did not log', after=mark)
    m.expect(r'@@end', 10, 'vm exits did not end', after=mark)
    raw = m.text()[mark:]
    ms = re.findall(r'\[vcpu\] cpus=\S+ exits=(\d+).*?pv_eoi=(\d+).*?by reason:([^\n]*)', raw)
    if not ms:
        raise Bad('no [vcpu] line in: ' + raw[-300:])
    ex, eoi, reasons = ms[-1]
    rs = {int(a): int(b) for a, b in re.findall(r'(\d+)=(\d+)', reasons)}
    return int(ex), int(eoi), rs


def guest(m, cmd, timeout=90):
    mark = m.mark()
    m.type("k kcmd vm exec '" + cmd + "'\n")
    m.expect(r'@@guest exit 0', timeout, 'guest command failed: ' + cmd, after=mark)
    m.expect(r'@@end', 10, 'command did not end', after=mark)


def hvcount(t):
    """guest exits per operation beside the hypervisor, and pv eoi in use"""
    m = t.m
    time.sleep(0.5)
    mark = m.mark(); a = exits(m, mark)
    time.sleep(2.5)
    mark = m.mark(); b = exits(m, mark)
    idle = {k: b[2].get(k, 0) - a[2].get(k, 0) for k in set(a[2]) | set(b[2])}
    if b[1] <= a[1]:
        raise Bad('pv eoi did not complete any interrupt: %d -> %d' % (a[1], b[1]))
    guest(m, 'dd if=/dev/zero of=/root/hvex bs=1024 count=64', 60)
    mark = m.mark(); c = exits(m, mark)
    disk = {k: c[2].get(k, 0) - b[2].get(k, 0) for k in set(b[2]) | set(c[2])}
    guest(m, 'busybox sha256sum /root/hvex', 60)
    mark = m.mark(); d = exits(m, mark)
    cpu = {k: d[2].get(k, 0) - c[2].get(k, 0) for k in set(c[2]) | set(d[2])}
    guest(m, 'busybox sh -c id', 60)
    mark = m.mark(); e = exits(m, mark)
    fork = {k: e[2].get(k, 0) - d[2].get(k, 0) for k in set(d[2]) | set(e[2])}
    guest(m, 'ping -c 2 -q -W 2 10.0.3.1', 60)
    mark = m.mark(); f = exits(m, mark)
    net = {k: f[2].get(k, 0) - e[2].get(k, 0) for k in set(e[2]) | set(f[2])}
    res = {'idle_2s': idle, 'disk64k': disk, 'cpu_sha64k': cpu, 'fork1': fork, 'ping2': net, 'pv_eoi_delta': f[1] - a[1],
           'total_delta': f[0] - a[0], 'reasons': f[2]}
    with open('/tmp/hvcount-%s.json' % m.key if hasattr(m, 'key') else '/tmp/hvcount.json', 'w') as fp:
        json.dump(res, fp, indent=1)
    print('HVCOUNT', json.dumps(res))


TESTS = {'hvcount': hvcount}
