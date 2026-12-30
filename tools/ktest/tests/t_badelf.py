# program files that lie about themselves: nothing of them may reach memory that is not theirs.
import re, struct
from klib import Bad
from states import PORT
import os
_T = os.path.dirname(os.path.realpath(__file__)) + '/..'
STATE = 'noask'
FAULTS_HANDLED = 'any'   # programs die on purpose
BUDGET = {'elf32_exec': 25, 'elf_lies': 80}
MARK = b'KLSEXEC!' * 64
AT32 = 0x08048000        # where every i386 program sits, and ordinary ram for the kernel


def elf32():
    h = b'\x7fELF' + bytes([1, 1, 1]) + bytes(9) + struct.pack('<HHIIIIIHHHHHH', 2, 3, 1, AT32, 52, 0, 0, 52, 32, 1, 0, 0, 0)
    return h + struct.pack('<IIIIIIII', 1, 0x1000, AT32, AT32, len(MARK), len(MARK), 5, 0x1000) + bytes(0x1000 - 84) + MARK


def segs(off, va, fsz, msz, typ=1, etype=2, dyn=None, entry=None):
    """a 64 bit program with one honest segment and one that lies; dyn: its file is the end of the file"""
    code = b'\xb8\x3c\x00\x00\x00\x31\xff\x0f\x05' + bytes(7)                  # exit(0)
    base = 0x400000 if etype == 2 else 0
    h = b'\x7fELF' + bytes([2, 1, 1]) + bytes(9) + struct.pack('<HHIQQQIHHHHHH', etype, 62, 1, entry or base + 0x1000, 64, 0, 0, 64, 56, 2, 0, 0, 0)
    p = struct.pack('<IIQQQQQQ', 1, 5, 0x1000, base + 0x1000, base + 0x1000, 16, 16, 0x1000)
    p += struct.pack('<IIQQQQQQ', typ, 6, off, va, va, fsz, msz, 0x1000)
    return h + p + bytes(0x1000 - 64 - 112) + code + (dyn or b'')


M = (1 << 64) - 1
FILES = {
    'wrap':   segs(M - 0xfff, 0x500000, 0x1000, 0x1000),                      # offset + size wraps to 0
    'wrapfar': segs(1 << 63, 0x500000, (1 << 63) + 0x1000, 0x1000),            # the same, no address any more
    'far':    segs(0x10000000000, 0x500000, 0x1000, 0x1000),
    'huge':   segs(0x1000, 0x500000, 16, 1 << 46),                            # more memory than there is room
    'kern':   segs(0x1000, 0xffffa00000000000, 16, 0x1000),                   # an address of the kernel
    'low':    segs(0x1000, 0x5000, 16, 0x1000),
    'vwrap':  segs(0x1000, M - 0xfff, 16, 0x3000),
    'entry':  segs(0x1000, 0x500000, 16, 0x1000, entry=0x800000000000),       # jumps to no address
    'dynoff': segs(M - 0xfff, 0x2000, 0x100, 0x100, 2, 3),                    # PT_DYNAMIC outside of the file
    'dynend': segs(0x1010, 0x1010, 0x100, 0x100, 2, 3, struct.pack('<QQ', 5, 5) * 2),   # no DT_NULL up to the end
}


# not in /tmp: a program's /tmp is not the one the kernel's own loader sees
def put(t, name, data):
    open(_T + '/web/' + name, 'wb').write(data)
    t.m.type('curl -so /home/user/%s http://10.0.2.100:%d/%s; chmod +x /home/user/%s\n' % (name, PORT, name, name))


def exec32(t):
    """kls exec of a 32 bit program does not write it over the kernel's memory"""
    m = t.m
    put(t, 'badelf32', elf32())
    mark = m.mark()
    m.type('kcmd kls start; k kcmd kls exec /home/user/badelf32; k kcmd runelf /nothing; echo done32 > /dev/kmsg\n')
    m.expect(r'\[kmsg\][^\n]*done32', 15, 'no answer', after=mark)
    t.note += ' ' + ' '.join(re.findall(r'kmsg\][^@\n]*@@([^\n]+)', m.text()[mark:]))[:300]
    log = m.text()[mark:]
    if '[KLS] Loaded segment' in log or 'KeBugCheckEx' in log:     # seen from the address space of whoever asked
        raise Bad('the kernel wrote the file to the address the file names')
    t.note += '; '.join(re.findall(r'\[KLS\][^\r\n]*', log))
    p = m.d + '/at32'
    m.cmd('pmemsave', {'val': AT32, 'size': 4096, 'filename': p})
    if open(p, 'rb').read(len(MARK)) == MARK:
        raise Bad('the file was copied to physical address %#x' % AT32)


def lies(t):
    """64 bit programs with wrong offsets, sizes and addresses end with an error"""
    m = t.m
    for n, d in FILES.items():
        put(t, 'badelf_' + n, d)
        mark = m.mark()
        # started by the shell as any program, and through the kernel's own loader
        m.type('/home/user/badelf_%s; kcmd runelf /home/user/badelf_%s; echo ran_%s $? > /dev/kmsg\n' % (n, n, n))
        r = m.wait(r'ran_%s \d+|KeBugCheckEx: entered' % n, 20, mark)
        if not r or 'ran' not in r.group(0):
            m.last_words()
            raise Bad('%s: %s' % (n, 'the kernel stopped' if r else 'no end'))
        t.note += ' ' + r.group(0)[4:]


TESTS = {'elf32_exec': exec32, 'elf_lies': lies}
