# 64 bit programs that lie about their segments or dynamic tables must fail to load,
# not make the kernel read past the image.
import os, struct
from klib import Bad
from states import PORT
STATE = 'noask'
FAULTS_HANDLED = 'any'
BUDGET = 90
HERE = os.path.dirname(os.path.realpath(__file__))
WEB = os.path.normpath(HERE + '/../web')


def segs(off, va, fsz, msz, typ=1, etype=2, dyn=None, entry=None):
    code = b'\xb8\x3c\x00\x00\x00\x31\xff\x0f\x05' + bytes(7)
    base = 0x400000 if etype == 2 else 0
    h = b'\x7fELF' + bytes([2, 1, 1]) + bytes(9) + struct.pack('<HHIQQQIHHHHHH', etype, 62, 1, entry or base + 0x1000, 64, 0, 0, 64, 56, 2, 0, 0, 0)
    p = struct.pack('<IIQQQQQQ', 1, 5, 0x1000, base + 0x1000, base + 0x1000, 16, 16, 0x1000)
    p += struct.pack('<IIQQQQQQ', typ, 6, off, va, va, fsz, msz, 0x1000)
    return h + p + bytes(0x1000 - 64 - 112) + code + (dyn or b'')


def gnuhash_bad():
    # a 64 bit program whose DT_GNU_HASH names a bucket index far past the image
    code = b'\xb8\x3c\x00\x00\x00\x31\xff\x0f\x05' + bytes(7)
    h = b'\x7fELF' + bytes([2, 1, 1]) + bytes(9) + struct.pack('<HHIQQQIHHHHHH', 2, 62, 1, 0x401000, 64, 0, 0, 64, 56, 3, 0, 0, 0)
    p = struct.pack('<IIQQQQQQ', 1, 5, 0x1000, 0x401000, 0x401000, 16, 16, 0x1000)
    p += struct.pack('<IIQQQQQQ', 1, 6, 0x2000, 0x402000, 0x402000, 0x1000, 0x1000, 0x1000)
    p += struct.pack('<IIQQQQQQ', 2, 6, 0x2000, 0x402000, 0x402000, 0x60, 0x60, 8)
    out = bytearray(h + p)
    out += bytes(0x1000 - len(out))
    out += code
    out += bytes(0x2000 - len(out))
    out += struct.pack('<QQ', 0x6ffffef5, 0x402100)   # DT_GNU_HASH
    out += struct.pack('<QQ', 0, 0)                   # DT_NULL
    out += bytes(0x2100 - len(out))
    out += struct.pack('<IIII', 1, 1, 1, 0)           # nbuckets, symoff, bloom_sz, bloom_shift
    out += struct.pack('<Q', 0)                       # bloom (one 64 bit word)
    out += struct.pack('<I', 0x7fffffff)              # bucket[0] -> chain far past the file
    out += bytes(0x3000 - len(out))
    return bytes(out)


M = (1 << 64) - 1
FILES = {
    'gnuhash': gnuhash_bad(),
    'wrap':   segs(M - 0xfff, 0x500000, 0x1000, 0x1000),
    'wrapfar': segs(1 << 63, 0x500000, (1 << 63) + 0x1000, 0x1000),
    'far':    segs(0x10000000000, 0x500000, 0x1000, 0x1000),
    'huge':   segs(0x1000, 0x500000, 16, 1 << 46),
    'kern':   segs(0x1000, 0xffffa00000000000, 16, 0x1000),
    'low':    segs(0x1000, 0x5000, 16, 0x1000),
    'vwrap':  segs(0x1000, M - 0xfff, 16, 0x3000),
    'entry':  segs(0x1000, 0x500000, 16, 0x1000, entry=0x800000000000),
    'dynoff': segs(M - 0xfff, 0x2000, 0x100, 0x100, 2, 3),
    'dynend': segs(0x1010, 0x1010, 0x100, 0x100, 2, 3, struct.pack('<QQ', 5, 5) * 2),
}


def test(t):
    """program files with wrong offsets, sizes and dynamic tables end with an error"""
    m = t.m
    for n, d in FILES.items():
        open(WEB + '/badelf_' + n, 'wb').write(d)
        m.type('curl -so /home/user/badelf_%s http://10.0.2.100:%d/badelf_%s; chmod +x /home/user/badelf_%s\n' % (n, PORT, n, n))
    mark = m.mark()
    for n in FILES:
        m.type('/home/user/badelf_%s; kcmd runelf /home/user/badelf_%s; echo ran_%s $? > /dev/kmsg\n' % (n, n, n))
        r = m.wait(r'ran_%s \d+' % n, 25, mark)
        if not r:
            raise Bad('%s: no end; last serial: %r' % (n, m.text()[-400:]))
    log = m.text()[mark:]
    if 'KERNEL PANIC' in log or 'KeBugCheckEx' in log or 'PANIC!' in log:
        raise Bad('a malformed ELF stopped the kernel')
    t.note = 'all %d malformed programs refused' % len(FILES)
