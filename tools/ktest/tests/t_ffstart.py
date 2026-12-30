# a whole fresh start with firefox on a page, for "ktest hunt firefox_start -n 30".
import os, shutil, time
import klib
from klib import Bad
from states import STATES, PORT, next_into
STATE = None
BUDGET = 150
HUNT_ONLY = True      # not part of "all": it boots from nothing every time


def test(t):
    """firefox opens its page within 120 s of a fresh start"""
    sig = klib.build_signature(t.tree)
    klib.use(sig)
    base = klib.roomy_disk(t.tree, sig)
    d = t.dir
    klib.overlay(d + '/disk.qcow2', base)
    with klib.fatmount(d + '/disk.qcow2') as mnt:
        klib.put_flags(mnt, t.tree, STATES['ff']['flags'], d)
        next_into(mnt)
    shutil.copyfile(klib.GOLD + '/laptop.vars', d + '/vars')
    klib.path5(d + '/vars')
    t.state = '%s/%s/' % (klib.CACHE, sig)      # a kept machine's disk stands on this build's: keeps it
    with klib.vm_slot():
        t.m = klib.Machine(d, d + '/disk.qcow2', d + '/vars', d + '/ram', share=True)
        klib.boot_menu(t.m)
        t0 = time.time()
        if not t.m.wait(r'\[wl\] title [^\n]*kanim', 120):
            raise Bad('no page after 120 s; ' + klib.asked(t.m))
        t.note = 'page after %.0f s' % (time.time() - t0)


TESTS = {'firefox_start': test}
