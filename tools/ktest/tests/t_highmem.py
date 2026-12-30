# run with KTEST_MEM=6G KTEST_FLAGS='kurono.pmmhigh=4 kurono.mmlk.roots=1': the page tables are above 4 gb then, like on a
# pc with much ram. an address cut to 32 bits shows up as a lock for no space.
import re
STATE='term'; BUDGET=60
def highmem(t):
    """page tables above 4 gb: the lock of a copy to a program is the lock of that program"""
    m=t.m; k=m.mark()
    for i in range(10):
        m.type('(true); ls /etc | (read a; echo round%d > /dev/kmsg); cat /proc/meminfo >/dev/null\n' % i); m.expect(r'\[kmsg\][^\n]*round%d' % i, 15, 'the terminal stopped at round %d' % i, after=k)
    s=open(m.d+'/serial.log',errors='replace').read(); L=re.findall(r'lock for no space: as=(\S+) cr3 as=(\S+) taken=(\S+) by (\S+)',s)
    t.note='no space %d, refused %d %s' % (len(L), s.count('second stripe refused'), L[:2])
    if L: raise Exception(t.note)
TESTS={'highmem': highmem}
