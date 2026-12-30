#!/usr/bin/env python3
# The disk layout page must fit the screen at 1280x800 and 2560x1600: the
# Continue button (accent coloured) must be fully inside the screen, not cut off.
import os, sys, time, shutil, subprocess
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import harness as H, vfw
from qrun import Boot
from PIL import Image
BASE='kurono.boot.nodecide=1 kurono.apthreads=1 kurono.installer.auto=1 kurono.setup.firstboot=test'
for res in ('1280x800','2560x1600'):
    w,h=map(int,res.split('x'))
    img,vf=H.new_disk('tlay'+res.split('x')[0],'vars_tlay'+res.split('x')[0])
    iso=f'{H.WORK}/tlay_{res}.iso'
    H.mkiso(iso, BASE+' kurono.setup.linux=alpine kurono.setup.lxdisk=part:4 kurono.setup.hold=layout kurono.res='+res)
    vfw.cd_setup(vf)
    b=Boot('tlay_'+res.split('x')[0],img,iso=iso,varsfile=vf,net=False,qx=['-global',f'VGA.xres={w}','-global',f'VGA.yres={h}'])
    n=b.wait_log(r'\[setup\] page layout',timeout=40); time.sleep(3)
    png=f'{H.T}/{res}_layout.png'
    ok=b.snap(png); b.kill()
    for p in (img,vf,iso):
        try: os.unlink(p)
        except FileNotFoundError: pass
    assert n>0 and ok, f'layout page {res} did not open'
    im=Image.open(png).convert('RGB')
    ys=[]
    for y in range(int(h*0.78),h):
        row=0
        for x in range(int(w*0.2),w):
            r,g,bl=im.getpixel((x,y))
            if r>110 and bl>80 and g<r-30 and g<bl+30 and max(r,g,bl)-min(r,g,bl)>45: row+=1
        if row>=40: ys.append(y)
    assert len(ys)>=15, f'{res}: no Continue button in the lower part of the layout page'
    assert max(ys) < h-20, f'{res}: Continue button cut off at screen bottom (ends y={max(ys)} of {h})'
    print(f'test_layout_fit: PASS {res} button y={min(ys)}..{max(ys)} of {h}')
