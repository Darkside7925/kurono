#!/usr/bin/env python3
# Reproduces shared-ESP install bugs on QEMU: reinstall over an existing shared
# install and a fresh install after the KURONO entry was deleted while an old
# shared loader and boot entry remain.
import os, sys, time, subprocess, shutil, json, tempfile
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import harness as H, vfw
from qrun import Boot
BASE='kurono.boot.nodecide=1 kurono.apthreads=1 kurono.installer.auto=1 kurono.setup.linux=none kurono.setup.download=0 kurono.setup.firstboot=test'

def kurono_bootnum(vf):
    j=tempfile.mktemp(suffix='.json')
    subprocess.run(['virt-fw-vars','-i',vf,'--output-json',j],check=True,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
    d=json.load(open(j)); os.unlink(j)
    pat=('\\EFI\\KURONO\\KURONO.EFI').encode('utf-16-le').hex()
    for v in d['variables']:
        if v['name'].startswith('Boot') and v['name'][4:].isdigit() and pat in v['data']:
            return int(v['name'][4:],16)

def boot_old_entry(tag, img, vf, expect):
    num=kurono_bootnum(vf); assert num is not None, 'no Kurono boot entry'
    vfw.set_vars(vf, {'BootNext': num.to_bytes(2,'little')})
    b=Boot(tag, img, varsfile=vf)
    n=b.wait_log(expect, timeout=40); txt=b.text(); b.kill()
    shutil.copyfile(f'{H.W}/{tag}.log', f'{H.T}/logs/{tag}.log')
    return n, txt

def case_reinstall():
    img,vf=H.new_disk('tshared_a','vars_tshared_a')
    iso=f'{H.WORK}/tshared_a0.iso'; H.mkiso(iso, BASE+' kurono.setup.boot=shared')
    n,log=H.setup_boot('tshared_a0', img, vf, iso, 70)
    assert n and '[installer] job done' in log and 'shared ESP: \\EFI\\KURONO' in log, 'shared install failed'
    iso=f'{H.WORK}/tshared_a1.iso'; H.mkiso(iso, BASE+' kurono.setup.reinstall=1 kurono.setup.boot=shared')
    n,log=H.setup_boot('tshared_a1', img, vf, iso, 70)
    assert n and '[installer] job done' in log and 'shared ESP: \\EFI\\KURONO' in log and 'shared ESP not written' not in log, 'shared reinstall did not write the loader'
    n2,txt=boot_old_entry('tshared_a_boot', img, vf, r'\[setup\] page (hello|welcome)')
    assert n2>0 and 'pinned KURONO partition' not in txt, 'old shared entry did not start the new system'
    print('case_reinstall: PASS (shared reinstall wrote loader; old entry booted page hello)')

def case_old_loader_own():
    img,vf=H.new_disk('tshared_b','vars_tshared_b')
    iso=f'{H.WORK}/tshared_b0.iso'; H.mkiso(iso, BASE+' kurono.setup.boot=shared kurono.datafs=kfs')
    n,log=H.setup_boot('tshared_b0', img, vf, iso, 70)
    assert n and '[installer] job done' in log and 'shared ESP: \\EFI\\KURONO' in log, 'old shared install failed'
    idx=H.part_idx(img,'KURONO'); assert idx
    H.sh(f'sgdisk -d {idx} {img}')
    iso=f'{H.WORK}/tshared_b1.iso'; H.mkiso(iso, BASE)
    n,log=H.setup_boot('tshared_b1', img, vf, iso, 70)
    assert n and '[installer] job done' in log and '[installer] old shared loader updated on 1' in log, 'own install did not repin the old loader'
    n2,txt=boot_old_entry('tshared_b_boot', img, vf, r'\[setup\] page (hello|welcome)')
    assert n2>0 and 'pinned KURONO partition' not in txt, 'old loader still looked for the old partition'
    print('case_old_loader_own: PASS (own install repinned old ESP loader; old entry booted page hello)')

case_reinstall()
case_old_loader_own()
print('test_shared_esp: PASS')
