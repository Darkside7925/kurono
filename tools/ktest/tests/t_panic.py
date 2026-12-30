# the kernel stops in bad places: the crash record must be on the disk, the next start must know, and the machine
# must start again.
import os, re, struct, time
import klib
from klib import Bad
STATE = 'noask'
FAULTS_HANDLED = 'crash'      # it stops on purpose
CODE = {'rbp': 6, 'rsp': 8, 'irq': 6, 'lock': 6, 'two': 6}


def files(disk):
    with klib.fatmount(disk, ro=True) as m:
        rd = lambda n: open(m + '/' + n, 'rb').read() if os.path.exists(m + '/' + n) else b''
        return rd('KPANIC.LOG'), rd('KBOOT.CFG')


def records(b):
    return {int(x): r for r in re.split(rb'(?=KCRASH 1 seq=)', b) for x in re.findall(rb'^KCRASH 1 seq=(\d+) kind=panic', r)}


def make(kind):
    def f(t):
        m = t.m
        old, _ = files(t.state + '/disk.qcow2')
        m.type('kcmd crash %s\n' % kind)
        if not m.wait(r'KeBugCheckEx: entered|KCRASH 1 seq=|HAL: panic reset', 25):   # two cpus write over each other
            raise Bad('it did not stop')
        t0 = time.time()
        while m.p.poll() is None and time.time() - t0 < 45:       # -no-reboot: a restart ends qemu
            time.sleep(0.2)
        back = m.p.poll() is not None
        m.kill()
        now, cfg = files(m.disk)
        had = records(old)
        new = {k: r for k, r in records(now).items() if k not in had}
        wrong = []
        if not back:
            wrong.append('no restart in 45 s')
        if not new:
            wrong.append('no record in KPANIC.LOG')
        elif len(new) > 1:
            wrong.append('%d records' % len(new))
        if new:
            r = new[max(new)].decode('utf-8', 'replace')
            code = re.search(r'\(stop 0x([0-9A-F]+)', r)
            if not code or int(code.group(1), 16) != CODE[kind]:
                wrong.append('the record says stop %s, not %d' % (code and code.group(1), CODE[kind]))
            if kind == 'two' and not re.search(r'r12=0x(A{16}|B{16})\b', r):
                wrong.append('the record is a mix of both')
        if len(cfg) < 180 or struct.unpack_from('<I', cfg, 164)[0] != CODE[kind]:
            wrong.append('KBOOT.CFG does not know of it')
        if wrong:
            raise Bad(', '.join(wrong))
        t.note += ' recorded, noted, started again after %.0f s' % (time.time() - t0)
    f.__doc__ = {'rbp': 'a crash with an unmapped address in rbp', 'rsp': 'a crash on a stack that is not there', 'irq': 'a crash in an interrupt',
                 'lock': 'a crash while another cpu holds the heap lock', 'two': 'two cpus crash at the same moment'}[kind] + ' leaves its record'
    return f


TESTS = {'panic_' + k: make(k) for k in CODE}
BUDGET = {n: 60 for n in TESTS}
