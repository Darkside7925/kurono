#!/usr/bin/env python3
# qrun.py: start OVMF + persistent vars + setup ISO/stick or installed nvme, append log, wait/kill
import os, subprocess, sys, time
W='/mnt/sda4/kw/realhw'
class Boot:
    def __init__(self, tag, disk, iso=None, stick=None, varsfile=None, mem='3G', smp='4', net=True, qx=()):
        self.tag=tag; self.log=f'{W}/{tag}.log'; self.mon=f'{W}/{tag}.mon'; self.qmp=f'{W}/{tag}.qmp'
        for p in (self.log, self.mon, self.qmp):
            try: os.unlink(p)
            except FileNotFoundError: pass
        vf = varsfile or f'{W}/vars.fd'
        if not os.path.exists(vf):
            os.makedirs(os.path.dirname(vf), exist_ok=True)
            with open('/usr/share/OVMF/OVMF_VARS_4M.fd','rb') as f: d=f.read()
            with open(vf,'wb') as f: f.write(d)
        cmd=['qemu-system-x86_64','-enable-kvm','-machine','q35','-cpu','host','-m',mem,'-smp',smp,
             '-drive','if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd',
             '-drive',f'if=pflash,format=raw,file={vf}',
             '-device','qemu-xhci,id=xhci']
        if iso:
            cmd += ['-drive',f'if=none,id=cd0,media=cdrom,format=raw,file={iso}','-device','ide-cd,drive=cd0,bus=ide.0','-boot','d']
        elif stick:
            cmd += ['-drive',f'if=none,id=stick,format=raw,file={stick}','-device','usb-storage,bus=xhci.0,drive=stick']
        cmd += ['-drive',f'if=none,id=d0,format=raw,file={disk},cache=writeback,discard=unmap,detect-zeroes=unmap',
                '-device','nvme,serial=kuronotest0,drive=d0',
                '-device','usb-tablet,bus=xhci.0','-device','usb-kbd,bus=xhci.0',
                '-vga','std','-global','VGA.vgamem_mb=64','-display','none',
                '-serial',f'file:{self.log}','-no-reboot',
                '-monitor',f'unix:{self.qmp},server,nowait','-qmp',f'unix:{self.qmp},server,nowait']
        # the monitor and qmp need different paths: the monitor uses .mon and qmp uses .qmp.
        cmd = [c for c in cmd]
        # rebuild the tail properly
        idx = cmd.index('-monitor')
        cmd = cmd[:idx] + ['-monitor',f'unix:{self.mon},server,nowait','-qmp',f'unix:{self.qmp},server,nowait']
        if net: cmd += ['-device','e1000,netdev=n0','-netdev','user,id=n0']
        else: cmd += ['-net','none']
        cmd += list(qx)
        self.out=f'{W}/{tag}.qemu.out'
        self.p=subprocess.Popen(cmd, stdout=open(self.out,'wb'), stderr=subprocess.STDOUT)
    def text(self):
        try:
            with open(self.log,'rb') as f: return f.read().decode('utf-8','replace')
        except FileNotFoundError: return ''
    def wait_log(self, rx, timeout=60, start=0):
        t0=time.time()
        while time.time()-t0 < timeout:
            r,x = self.grep(rx)
            if len(r) > start: return len(r)
            if self.p.poll() is not None: return -1
            time.sleep(0.05)
        return 0
    def grep(self, rx):
        import re
        try:
            b=open(self.log,'rb').read().decode('utf-8','replace')
        except FileNotFoundError: return [], ''
        return re.findall(rx,b), b
    def alive(self): return self.p.poll() is None
    def wait_exit(self, timeout=60):
        try: self.p.wait(timeout=timeout); return True
        except subprocess.TimeoutExpired: return False
    def kill(self):
        if self.p.poll() is None:
            self.p.kill(); self.p.wait()
    def snap(self, out):
        import socket
        s=socket.socket(socket.AF_UNIX); s.connect(self.mon); s.settimeout(3)
        try: s.recv(65536)
        except Exception: pass
        if os.path.exists(out): os.remove(out)
        s.send((f'screendump {out} -f png\n').encode()); time.sleep(1.2); s.close()
        return os.path.exists(out)
    def qcmd(self, cmd, args=None):
        import json, socket
        s=socket.socket(socket.AF_UNIX); s.connect(self.qmp); s.settimeout(5)
        f=s.makefile('rw'); f.readline()
        def send(c,a=None):
            f.write(json.dumps({'execute':c, **({'arguments':a} if a else {})})+'\n'); f.flush()
            while True:
                l=json.loads(f.readline())
                if 'return' in l or 'error' in l: return l
        send('qmp_capabilities')
        r=send(cmd,args); s.close(); return r
    def type(self, text, delay=0.06):
        import json, socket, time
        m={' ':'spc','-':'minus','.':'dot','/':'slash','\n':'ret'}
        s=socket.socket(socket.AF_UNIX); s.connect(self.qmp); s.settimeout(5)
        f=s.makefile('rw'); f.readline()
        def cmd(c,a=None):
            f.write(json.dumps({'execute':c, **({'arguments':a} if a else {})})+'\n'); f.flush()
            while True:
                l=json.loads(f.readline())
                if 'return' in l or 'error' in l: return l
        cmd('qmp_capabilities')
        for ch in text:
            q=m.get(ch, ch.lower() if ch.isupper() else ch)
            keys=[{'type':'qcode','data':q}]
            if ch.isupper(): keys=[{'type':'qcode','data':'shift'}]+keys
            cmd('send-key',{'keys':keys}); time.sleep(delay)
        s.close()
    def powerdown(self):
        try: self.qcmd('system_powerdown')
        except Exception: pass
