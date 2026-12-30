#!/usr/bin/env python3
import os, sys, shutil, subprocess, time, hashlib, re, json, tempfile
sys.path.insert(0,os.path.dirname(os.path.abspath(__file__)))
from qrun import Boot
import vfw
ROOT=os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
W=os.environ.get('REALHW_DIR','/mnt/sda4/kw/realhw')
T=os.environ.get('INSTTEST_DIR','$HOME/kw/insttest')
WORK=os.environ.get('INSTTEST_WORK', f'{T}/work')
BASE=f'{T}/work/base.img'
MT='MTOOLS_SKIP_CHECK=1'

def sh(cmd, check=True, **kw):
    return subprocess.run(cmd, shell=True, check=check, text=True, capture_output=True, **kw)

def ensure_base():
    if not os.path.exists(BASE):
        os.makedirs(WORK, exist_ok=True)
        if not os.path.exists(f'{W}/disk.img'):
            sh(f'bash {ROOT}/tools/qemu-test/realhw/mkdisk.sh')
        sh(f'cp --sparse=always {W}/disk.img {BASE}')

def part_idx(img, name):
    o=sh(f'sgdisk -p {img}').stdout
    for l in o.splitlines():
        p=l.split()
        if len(p)>=7 and p[-1]==name: return int(p[0])
    return None

def part_info(img, idx):
    o=sh(f'sgdisk -i {idx} {img}').stdout
    d={}
    for l in o.splitlines():
        for k in ('Partition name','Partition GUID code','Partition unique GUID','First sector','Last sector'):
            if l.startswith(k):
                if k in ('First sector','Last sector'):
                    d[k]=int(re.search(r'First sector:\s*(\d+)',l).group(1) if k=='First sector' else re.search(r'Last sector:\s*(\d+)',l).group(1))
                elif k=='Partition name':
                    d[k]=re.search(r"Partition name: '(.*)'",l).group(1)
                elif k=='Partition GUID code':
                    d[k]=re.search(r'Partition GUID code:\s*(\S+)',l).group(1)
                else:
                    d[k]=re.search(r'Partition unique GUID:\s*(\S+)',l).group(1)
    return d

def part_hash(img, first, last):
    import hashlib, os as _os
    fd=os.open(img, os.O_RDONLY)
    lo,hi=first*512,(last+1)*512
    BLK=1<<20
    h=hashlib.sha256(); seen=set(); pos=lo
    try:
        while pos<hi:
            try: d=os.lseek(fd,pos,os.SEEK_DATA)
            except OSError: break
            if d>=hi: break
            try: e=os.lseek(fd,d,os.SEEK_HOLE)
            except OSError: e=hi
            if e>hi: e=hi
            b0=(d-lo)//BLK; b1=(e-1-lo)//BLK
            for bi in range(b0,b1+1):
                if bi in seen: continue
                seen.add(bi)
                off=lo+bi*BLK; n=min(BLK,hi-off)
                b=os.pread(fd,n,off)
                if b.count(0)==len(b): continue
                h.update(bi.to_bytes(8,'little')); h.update(b)
            pos=e
    finally:
        os.close(fd)
    return h.hexdigest()

def esp_tree(img, idx):
    o=subprocess.run(f'sgdisk -i {idx} {img}', shell=True, text=True, capture_output=True).stdout
    first=int(re.search(r'First sector:\s*(\d+)',o).group(1))
    last=int(re.search(r'Last sector:\s*(\d+)',o).group(1))
    tmp=tempfile.mkdtemp(prefix='esp.', dir=WORK)
    subprocess.run(f'MTOOLS_SKIP_CHECK=1 mcopy -s -n -i "{img}@@{first*512}" ::/ "{tmp}/"', shell=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    out={}
    for dp,dn,fn in os.walk(tmp):
        for f in fn:
            p=os.path.join(dp,f); rel=os.path.relpath(p,tmp)
            out[rel]=hashlib.sha256(open(p,'rb').read()).hexdigest()
    shutil.rmtree(tmp)
    return out

def snapshot(img, esp_idxs=(1,6)):
    # all current partitions except KURONO / KURONO-DATA / KURONO-LINUX
    o=sh(f'sgdisk -p {img}').stdout
    parts=[]
    for l in o.splitlines():
        p=l.split()
        if len(p)>=7 and p[0].isdigit():
            if p[-1] in ('KURONO','KURONO-DATA','KURONO-LINUX'): continue
            parts.append(int(p[0]))
    d={'parts':{}, 'esp':{}}
    for idx in parts:
        info=part_info(img,idx)
        d['parts'][idx]={'info':info, 'sha':part_hash(img,info['First sector'],info['Last sector'])}
    for idx in esp_idxs:
        try: d['esp'][idx]=esp_tree(img,idx)
        except Exception: pass
    return d

def snap_diff(a,b):
    bad=[]
    for k in sorted(set(a['parts'])|set(b['parts'])):
        if a['parts'].get(k)!=b['parts'].get(k): bad.append(f'part p{k} changed')
    for k in sorted(set(a['esp'])|set(b['esp'])):
        if a['esp'].get(k)!=b['esp'].get(k):
            # list changed files
            ea=a['esp'][k]; eb=b['esp'][k]
            ch=[f for f in sorted(set(ea)|set(eb)) if ea.get(f)!=eb.get(f)]
            bad.append(f'esp p{k} changed: {ch}')
    return bad

def mkiso(out, flags):
    # build test ISO with GRUB default Kurono Setup and chainloader flags
    t=tempfile.mkdtemp(prefix='iso.', dir=WORK)
    sh(f'cp {ROOT}/build/boot/iso_esp.img {t}/esp.img')
    grub=f'''set timeout=0
set default=0
search --no-floppy --file --set=root /boot/kurono_efi.efi
menuentry "Kurono Setup" {{
    echo "Loading Kurono Setup (installer / first-setup)..."
    chainloader /boot/kurono_setup.efi {flags}
}}
'''
    open(f'{t}/grub.cfg','w').write(grub)
    sh(f'grub-mkstandalone -O x86_64-efi -o {t}/grubx64.efi --modules="part_msdos part_gpt fat normal search chain configfile echo all_video gfxterm" --locales= --fonts= "boot/grub/grub.cfg={t}/grub.cfg"')
    sh(f'mdel -i "{t}/esp.img" ::EFI/BOOT/BOOTX64.EFI || true')
    sh(f'MTOOLS_SKIP_CHECK=1 mcopy -o -i "{t}/esp.img" {t}/grubx64.efi ::EFI/BOOT/BOOTX64.EFI')
    os.makedirs(f'{t}/d', exist_ok=True); sh(f'cp {t}/esp.img {t}/d/efi.img')
    if os.path.exists(out): os.unlink(out)
    sh(f'xorriso -as mkisofs -o {out} -R -J --efi-boot efi.img --efi-boot-part --efi-boot-image {t}/d', check=True)
    shutil.rmtree(t)

def new_disk(name, vars_name):
    ensure_base()
    img=f'{WORK}/{name}.img'
    sh(f'cp --sparse=always {BASE} {img}')
    vf=f'{WORK}/{vars_name}.fd'
    sh(f'cp /usr/share/OVMF/OVMF_VARS_4M.fd {vf}')
    return img, vf

def setup_boot(tag, img, vf, iso, timeout=90):
    vfw.cd_setup(vf)
    b=Boot(tag, img, iso=iso, varsfile=vf, net=True)
    n=b.wait_log(r'\[setup\] page (done|error)', timeout=timeout)
    time.sleep(1.0)
    b.kill()
    log=b.text()
    sh(f'cp {W}/{tag}.log {T}/logs/{tag}.log')
    return n, log

def kroot_offset(img, name='KURONO'):
    idx=part_idx(img,name)
    if idx is None: return None
    info=part_info(img,idx)
    return info['First sector']*512

def write_kfiles(img, kboot=None, kflags=None, setup_cfg=None):
    off=kroot_offset(img)
    env=dict(os.environ, MTOOLS_SKIP_CHECK='1')
    if kboot is not None:
        open(f'{WORK}/_kb','wb').write(kboot)
        subprocess.run(f'mcopy -o -i "{img}@@{off}" {WORK}/_kb ::KBOOT.CFG', shell=True, check=True, env=env)
    if kflags is not None:
        open(f'{WORK}/_kf','w').write(kflags+'\n')
        subprocess.run(f'mcopy -o -i "{img}@@{off}" {WORK}/_kf ::KFLAGS.TXT', shell=True, check=True, env=env)

def fresh_kboot():
    p=f'{WORK}/_kb0'
    sh(f'python3 {ROOT}/tools/kboot/mkkboot.py {p}')
    return open(p,'rb').read()
