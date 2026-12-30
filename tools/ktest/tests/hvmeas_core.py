import os, re, time, json, threading, subprocess
from klib import Bad
from states import PORT
HERE = os.path.dirname(os.path.realpath(__file__))
WEB = PORT


def ensure_web():
    p = HERE + '/../web/hvbench.bin'
    if os.path.exists(p) and os.path.getsize(p) == 4 << 20:
        return
    tmp = '%s.%d' % (p, threading.get_ident())
    data = bytes([(i * 73 + 11) & 255 for i in range(1 << 20)]) * 4
    with open(tmp, 'wb') as f:
        f.write(data)
    os.replace(tmp, p)


def kout(m, text, timeout=120, name=None):
    mark = m.mark()
    m.type(text + '\n')
    m.expect(r'@@end', timeout, (name or text[:30]) + ': no end', after=mark)
    raw = m.text()[mark:]
    lines = []
    for l in raw.splitlines():
        if 'kmsg' in l and '@@' in l:
            body = l.split('@@', 1)[1]
            if body.startswith('end'):
                continue
            lines.append(body)
    return '\n'.join(lines), raw


def rtime(out):
    m = re.search(r'real\s+(\d+)m\s*([\d.]+)s', out)
    if not m:
        return None
    return (int(m.group(1)) * 60 + float(m.group(2))) * 1000.0


def ruser(out):
    m = re.search(r'user\s+(\d+)m\s*([\d.]+)s', out)
    if not m:
        return None
    return (int(m.group(1)) * 60 + float(m.group(2))) * 1000.0


def collect_idle(m, secs=62, alpine=False):
    mark = m.mark()
    time.sleep(secs)
    raw = m.text()[mark:]
    res = {'framehist': [], 'vcpu': [], 'hyper': [], 'vmmem': []}
    for l in raw.splitlines():
        if '[framehist]' in l and 'avg_us=' in l:
            r = re.search(r'\[framehist\] .*avg_us=(\d+) full=(\d+) \| max_us=(\d+)', l)
            if r:
                res['framehist'].append({'avg_us': int(r.group(1)), 'full': int(r.group(2)), 'max_us': int(r.group(3))})
        if '[vcpu] cpus=' in l:
            r = re.search(r'\[(\d+)\] \[vcpu\] cpus=(\S+) exits=(\d+) stays=(\d+) halts=(\d+) yields=(\d+)', l)
            if r:
                res['vcpu'].append({'t': int(r.group(1)), 'cpus': r.group(2), 'exits': int(r.group(3)), 'stays': int(r.group(4)), 'halts': int(r.group(5)), 'yields': int(r.group(6))})
        if '[hyper] exits so far:' in l:
            t = re.search(r'^\[(\d+)\]', l)
            vals = {}
            for k, v in re.findall(r'(\w[\w-]*|longest-silence|kcycles) (\d+)', l):
                vals[k] = int(v)
            if t:
                res['hyper'].append({'t': int(t.group(1)), 'v': vals})
        if '[vmmem] guest' in l:
            r = re.search(r'\[(\d+)\] \[vmmem\] guest (\d+) MB, resident (\d+) MB', l)
            if r:
                res['vmmem'].append({'t': int(r.group(1)), 'mb': int(r.group(2)), 'resident': int(r.group(3))})
    if res['vcpu'] and len(res['vcpu']) >= 2:
        a, b = res['vcpu'][0], res['vcpu'][-1]
        dt = (b['t'] - a['t']) / 1000.0
        if dt > 0:
            res['vcpu_exits_per_s'] = round((b['exits'] - a['exits']) / dt, 1)
    if res['hyper'] and len(res['hyper']) >= 2:
        a, b = res['hyper'][0], res['hyper'][-1]
        dt = (b['t'] - a['t']) / 1000.0
        if dt > 0:
            def total(d):
                keys = ['cpuid','call','cr','rdmsr','wrmsr','xsetbv','ept','init','sipi','mtrr','nmi','timer','touched']
                return sum(d.get(k, 0) for k in keys)
            res['hyper_exits_per_s'] = round((total(b['v']) - total(a['v'])) / dt, 1)
            res['hyper_call_per_s'] = round((b['v'].get('call', 0) - a['v'].get('call', 0)) / dt, 1)
            res['hyper_timer_per_s'] = round((b['v'].get('timer', 0) - a['v'].get('timer', 0)) / dt, 1)
    if res['framehist']:
        av = [x['avg_us'] for x in res['framehist']]
        res['frame_avg_us_mean'] = round(sum(av) / len(av), 1)
        res['frame_max_us'] = max(x['max_us'] for x in res['framehist'])
        res['frame_full'] = sum(x['full'] for x in res['framehist'])
    return res


def measure(m, name, alpine=False, hyper=False):
    ensure_web()
    res = {'case': name, 'hyper': hyper, 'alpine': alpine}
    base = 'http://10.0.2.100:%d' % PORT
    if alpine:
        mark = m.mark()
        m.type('k kguest start alpine\n')
        m.expect(r'\[vmhost\] guest running', 150, 'the guest did not start', after=mark)
        m.expect(r'@@guest tools', 300, 'the guest tools did not come', after=mark)
        m.expect(r'@@end', 20, 'kguest start did not end', after=mark)
        raw = m.text()[mark:]
        a = re.search(r'\[(\d+)\] \[vmhost\] starting alpine', raw)
        b = re.search(r'\[(\d+)\] \[vmhost\] guest agent up', raw)
        if a and b:
            res['alpine_start_ms'] = int(b.group(1)) - int(a.group(1))
        time.sleep(4)
    res['idle'] = collect_idle(m, 62, alpine)
    mark = m.mark()
    m.type('k gfxbench run\n')
    m.expect(r'\[gfxbench\] done:', 40, 'gfxbench did not finish', after=mark)
    txt = m.text()[mark:]
    r = re.search(r'\[gfxbench\] done: (.*)', txt)
    if r:
        res['gfxbench'] = r.group(1).strip()
    # kurono host workloads
    out, raw = kout(m, "k bash -c 'time (i=0; while [ $i -lt 50000 ]; do i=$((i+1)); done)'", 120, 'cpu')
    res['cpu_ms'] = rtime(out)
    out, raw = kout(m, "k bash -c 'time (i=0; while [ $i -lt 200 ]; do /system/bin/busybox true; i=$((i+1)); done)'", 180, 'fork')
    res['fork_ms'] = rtime(out)
    out, raw = kout(m, "k bash -c 'time (dd if=/dev/zero of=/home/user/hvbench bs=1M count=32 2>/dev/null; sync)'", 180, 'disk')
    res['disk_ms'] = rtime(out)
    out, raw = kout(m, "k bash -c 'time /system/bin/busybox sha256sum /home/user/hvbench'", 180, 'mem')
    res['mem_ms'] = rtime(out)
    res['mem_user_ms'] = ruser(out)
    res['mem_pass'] = bool(re.search(r'[0-9a-f]{64}', out))
    out, raw = kout(m, "k bash -c 'time curl -s -o /dev/null %s/hvbench.bin'" % base, 180, 'net')
    res['net_ms'] = rtime(out)
    if res['net_ms'] is None:
        out, raw = kout(m, "k bash -c 'time wget -q -O /dev/null %s/hvbench.bin'" % base, 180, 'net2')
        res['net_ms'] = rtime(out)
    if alpine:
        out, raw = kout(m, 'k kcmd vm exec dd if=/dev/zero of=/root/hvbench bs=1M count=32', 120, 'guest disk')
        res['guest_disk_raw'] = out
        mm = re.search(r'copied, ([\d.]+) s', out)
        if mm:
            res['guest_disk_ms'] = float(mm.group(1)) * 1000.0
        def gtime(script, tag):
            out, raw = kout(m, "k kguest exec '%s'" % script, 180, tag)
            mm = re.search(r'(\d+\.\d+)\s+(\d+\.\d+)', out)
            t = None
            if mm:
                t = (float(mm.group(2)) - float(mm.group(1))) * 1000.0
            return t, out
        res['guest_cpu_ms'], res['guest_cpu_out'] = gtime('t0=$(cut -d" " -f1 /proc/uptime); busybox sha256sum /root/hvbench >/dev/null; t1=$(cut -d" " -f1 /proc/uptime); echo $t0 $t1', 'guest cpu')
        res['guest_fork_ms'], res['guest_fork_out'] = gtime('t0=$(cut -d" " -f1 /proc/uptime); i=0; while [ $i -lt 50 ]; do busybox true; i=$((i+1)); done; t1=$(cut -d" " -f1 /proc/uptime); echo $t0 $t1', 'guest fork')
        res['guest_net_ms'], res['guest_net_out'] = gtime('t0=$(cut -d" " -f1 /proc/uptime); wget -q -O /dev/null '+base+'/hvbench.bin; t1=$(cut -d" " -f1 /proc/uptime); echo $t0 $t1', 'guest net')
        res['guest_disk_out'] = res.get('guest_disk_raw', '')[:300]
    with open('/tmp/hvmeas-%s.json' % name, 'w') as f:
        json.dump(res, f, indent=1)
    if res.get('cpu_ms') is None or res.get('mem_ms') is None or not res.get('mem_pass'):
        raise Bad('a host workload failed: ' + json.dumps(res)[:600])
