#!/usr/bin/env python3
# First boot with Linux chosen and a fake Intel GPU must finish without network:
# the finish page must not sit waiting out the 90 s online loop.
import os, sys, time, re, shutil, subprocess
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import harness as H, vfw
from qrun import Boot
flags='kurono.boot.nodecide=1 kurono.apthreads=1 kurono.installer.auto=1 kurono.setup.firstboot=test kurono.setup.linux=alpine kurono.setup.lxdisk=part:4'
img,vf=H.new_disk('toff','vars_toff')
iso=f'{H.WORK}/toff.iso'; H.mkiso(iso,flags)
vfw.cd_setup(vf)
b=Boot('toff_inst',img,iso=iso,varsfile=vf,net=False)
n=b.wait_log(r'\[setup\] page (done|error)',timeout=80); time.sleep(1); b.kill()
assert n and '[installer] job done' in b.text(), 'offline setup install failed'
H.write_kfiles(img,kboot=H.fresh_kboot(),kflags='kurono.boot.nodecide=1 kurono.apthreads=1 kurono.installer.auto=1 kurono.setup.firstboot=test kurono.ken.enforce=0 kurono.gfxpci=8086:5917')
b=Boot('toff_first',img,varsfile=vf,net=False)
n=b.wait_log(r'\[setupstate\] SETUP\.CFG: done',timeout=50)
ex=b.wait_exit(timeout=30)
if not ex: b.kill()
txt=b.text(); shutil.copyfile(f'{H.W}/toff_first.log',f'{H.T}/logs/toff_first.log')
mfin=re.search(r'\[(\d+)\] \[setup\] page finish',txt)
mdone=re.search(r'\[(\d+)\] \[setupstate\] SETUP\.CFG: done',txt)
for p in (img,vf,iso):
    try: os.unlink(p)
    except FileNotFoundError: pass
assert n>0 and mfin and mdone, 'offline first boot did not finish'
delay=int(mdone.group(1))-int(mfin.group(1))
assert delay < 15000, f'finish page waited {delay} ms for a network that is not there'
print(f'test_firstboot_offline: PASS (finished {delay} ms after the finish page)')
