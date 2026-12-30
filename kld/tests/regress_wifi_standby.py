#!/usr/bin/env python3
# regress_wifi_standby.py: QEMU/KVM standby gate for wifi + native wired.
# env: KERNEL, WS_PACK, WS_DISK, WS_OUT, WS_PORT. builds hwsim if WS_BUILD=1.
#!/usr/bin/env python3
import os, sys, time, shutil, socket, struct, subprocess, threading, http.server, socketserver, re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KERNEL = Path(os.environ.get('KERNEL', str(ROOT / 'build/kurono_base.elf')))
PACK = Path(os.environ.get('WS_PACK', str(ROOT / 'build/pack/KLDSIM.ELF')))
BASE = Path(os.environ.get('WS_DISK', '$HOME/kw/testdisk.img'))
OUT = Path(os.environ.get('WS_OUT', str(ROOT / 'build/wifi_standby_test')))
PORT = int(os.environ.get('WS_PORT', '18080'))
READY_S = int(os.environ.get('WS_READY', '180'))   # a loaded host boots slowly
TAG = os.environ.get('WS_TAG', 'ws2')
if os.environ.get('WS_BUILD') == '1' or not PACK.exists():
    subprocess.run(['make', '-C', str(ROOT / 'kld'), 'driver=hwsim', '-j4'], check=True)
    PACK.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(['objcopy', '--strip-debug', str(ROOT / 'kld/build/hwsim/kld-hwsim.elf'), str(PACK)], check=True)
IMG_DIR = OUT / (TAG + '_work')
IMG_DIR.mkdir(parents=True, exist_ok=True)

def run(cmd, **kw):
    return subprocess.run(cmd, check=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, **kw)

def make_disk(name, base, pack=True, safe=False):
    p = IMG_DIR / (name + '.img')
    if p.exists(): p.unlink()
    run(['cp', '--sparse=always', str(base), str(p)])
    if pack:
        run(['mcopy', '-o', '-i', f'{p}@@1048576', str(PACK), '::KLDSIM.ELF'])
    else:
        subprocess.run(['mdel', '-i', f'{p}@@1048576', '::KLDSIM.ELF'], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    if safe:
        b = bytearray(512)
        struct.pack_into('<I', b, 0, 0x544F424B)
        struct.pack_into('<H', b, 4, 1)
        struct.pack_into('<I', b, 12, 4)  # F_SAFE_ONCE
        h = 2166136261
        for x in b[:508]: h = ((h ^ x) * 16777619) & 0xffffffff
        struct.pack_into('<I', b, 508, h)
        kf = IMG_DIR / (name + '.kf')
        kf.write_bytes(b)
        run(['mcopy', '-o', '-i', f'{p}@@1048576', str(kf), '::KBOOT.CFG'])
    return p

def make_iso(tag, flags):
    d = IMG_DIR / ('iso_' + tag)
    if d.exists(): shutil.rmtree(d)
    (d / 'boot/grub').mkdir(parents=True)
    iso = IMG_DIR / (tag + '.iso')
    if iso.exists(): iso.unlink()
    grub = f'''insmod all_video\ninsmod multiboot2\ninsmod efi_gop\ninsmod vbe\ninsmod gfxterm\nset gfxmode=auto\nterminal_output gfxterm\nset timeout=0\nset default=0\nmenuentry "t" {{\n  set gfxpayload=keep\n  multiboot2 /boot/kurono_base.elf kurono.autologin=1 kurono.apthreads=1 {flags}\n  boot\n}}\n'''
    (d / 'boot/grub/grub.cfg').write_text(grub)
    shutil.copyfile(KERNEL, d / 'boot/kurono_base.elf')
    run(['grub-mkrescue', '-o', str(iso), str(d)])
    shutil.rmtree(d)
    return iso

def boot(tag, disk, flags, stop_re, timeout=90, start_http=False):
    log = OUT / f'{TAG}_{tag}.log'
    mon = OUT / f'{TAG}_{tag}.mon'
    iso = make_iso(tag, flags)
    if log.exists(): log.unlink()
    if mon.exists(): mon.unlink()
    cmd = ['qemu-system-x86_64', '-enable-kvm', '-cpu', 'host', '-smp', '4', '-m', '2048',
           '-boot', 'd', '-cdrom', str(iso),
           '-drive', f'file={disk},if=none,id=nv0,format=raw', '-device', 'nvme,drive=nv0,serial=kurono_smoke',
           '-netdev', 'user,id=n0', '-device', 'e1000e,netdev=n0',
           '-device', 'qemu-xhci,id=xh', '-device', 'usb-kbd,bus=xh.0', '-device', 'usb-tablet,bus=xh.0',
           '-vga', 'std', '-global', 'VGA.vgamem_mb=64', '-display', 'none', '-no-reboot',
           '-serial', f'file:{log}', '-monitor', f'unix:{mon},server,nowait']
    qp = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    def moncmd(c):
        for _ in range(100):
            try:
                s = socket.socket(socket.AF_UNIX); s.settimeout(1); s.connect(str(mon)); time.sleep(0.1)
                try: s.recv(65536)
                except Exception: pass
                s.sendall((c + '\n').encode()); time.sleep(0.2); s.close(); print('MON', c, flush=True); return True
            except Exception:
                time.sleep(0.1)
        return False
    def readlog():
        try: return log.read_text(errors='replace')
        except FileNotFoundError: return ''
    def wait_any(pats, secs):
        end = time.time() + secs
        while time.time() < end:
            t = readlog()
            for p in pats:
                if re.search(p, t): return p
            if qp.poll() is not None: return None
            time.sleep(0.2)
        return None
    rc = None
    if tag == 'standby':
        if not wait_any([r'\[wiauto\] standby marker=ready', r'\[wiauto\] standby FAIL'], READY_S):
            rc = ('no_ready', readlog())
        else:
            time.sleep(0.5); moncmd('set_link n0 off')
            if not wait_any([r'\[wiauto\] standby marker=wifi', r'\[wiauto\] standby FAIL'], READY_S):
                rc = ('no_wifi', readlog())
            else:
                time.sleep(0.5); moncmd('set_link n0 on')
                if not wait_any([r'\[wiauto\] standby PASS', r'\[wiauto\] standby FAIL'], READY_S):
                    rc = ('no_pass', readlog())
                else:
                    rc = ('done', readlog())
    else:
        if not wait_any([stop_re, r'\[wiauto\] wiredonly FAIL'], timeout):
            rc = ('timeout', readlog())
        else:
            time.sleep(1.0)
            rc = ('done', readlog())
    # graceful/force stop
    qp.terminate()
    try: qp.wait(timeout=3)
    except Exception:
        qp.kill(); qp.wait()
    try: iso.unlink()
    except Exception: pass
    try: mon.unlink()
    except Exception: pass
    return rc[0], rc[1], log

# HTTP server: serve in-process on background thread
class Quiet(http.server.SimpleHTTPRequestHandler):
    def log_message(self, *a): pass
import functools
socketserver.TCPServer.allow_reuse_address = True
httpd = socketserver.TCPServer(('0.0.0.0', PORT), functools.partial(Quiet, directory='/tmp/ws_http'))
th = threading.Thread(target=httpd.serve_forever, daemon=True); th.start()

def first_dhcp_ts(logtext):
    m = re.search(r'^\[(\d+)\] \[dhcp\] lease bound', logtext, re.M)
    return int(m.group(1)) if m else None

fails = []
def check(cond, msg):
    print(('PASS ' if cond else 'FAIL ') + msg, flush=True)
    if not cond: fails.append(msg)

# 1. standby (with ARP flood + cable download + set_link transitions)
disk = make_disk('standby', BASE, True)
res, log, path = boot('standby', disk, f'kurono.kld.auto=hwsim kurono.kld.hwsim.arp=1 kurono.wiauto=standby kurono.wiauto.port={PORT}', r'\[wiauto\] standby PASS', 90)
check(res == 'done', f'standby run finished ({res}) log={path}')
check('[wiauto] standby marker=ready cable=preferred backend=native arp=kept' in log, 'standby native cable ready with arp kept')
check('[wiauto] standby marker=wifi cable=out backend=kld' in log, 'standby traffic moved to wifi')
check('[wiauto] standby PASS' in log and 'arp=kept' in log, 'standby PASS and arp still kept')
m = re.search(r'standby PASS .*natttx=(\d+)', log); check(bool(m and int(m.group(1)) > 0), 'native cable tx increased after return')
m = re.search(r'marker=wifi .*kldtx=(\d+)', log); check(bool(m and int(m.group(1)) > 0), 'wifi kld tx increased after cable off')
ts = first_dhcp_ts(log); check(ts is not None and ts <= 1000, f'wired DHCP bound early (ts={ts} ms)')
check('[hwtrial] wifi: healthy, mark cleared' in log, 'wifi guard healthy')
check('left off this boot' not in log, 'no false left-off notification on first boot')

# WS_ONLY=standby: just the cable out / cable back round, to repeat it often
if os.environ.get('WS_ONLY') == 'standby':
    print('WS_TEST ' + ('FAIL ' + '; '.join(fails) if fails else 'PASS'))
    sys.exit(1 if fails else 0)

# 2. removed pack: no KLDSIM.ELF, wired works
disk = make_disk('removed', BASE, False)
res, log, path = boot('removed', disk, f'kurono.kld.auto=hwsim kurono.wiauto=wiredonly kurono.wiauto.port={PORT}', r'\[wiauto\] wiredonly PASS', 60)
check(res == 'done', f'removed run finished ({res}) log={path}')
check('[wiauto] wiredonly PASS' in log and 'wired=1' in log, 'wiredonly PASS with pack removed')
check('launching /usr/bin/kld-hwsim' not in log, 'pack removed: no wifi container launched')
ts = first_dhcp_ts(log); check(ts is not None and ts <= 1000, f'removed: wired DHCP early (ts={ts} ms)')

# 3. crashing wifi container: wired survives its crash
disk = make_disk('crash', BASE, True)
res, log, path = boot('crash', disk, f'kurono.kld.auto=hwsim kurono.faultinject=kld:hwsim:segv-always kurono.wiauto=wiredonly kurono.wiauto.port={PORT}', r'\[wiauto\] wiredonly PASS', 70)
check(res == 'done', f'crash run finished ({res}) log={path}')
check('[kld] faultinject: segv now' in log, 'crash: wifi container segv occurred')
check('[wiauto] wiredonly PASS' in log, 'crash: wiredonly PASS')
ts = first_dhcp_ts(log); check(ts is not None and ts <= 1000, f'crash: wired DHCP early (ts={ts} ms)')

# 4. missing firmware container: exits cleanly, wired survives
disk = make_disk('nofw', BASE, True)
res, log, path = boot('nofw', disk, f'kurono.kld.auto=hwsim-nofw kurono.wiauto=wiredonly kurono.wiauto.port={PORT}', r'\[wiauto\] wiredonly PASS', 60)
check(res == 'done', f'nofw run finished ({res}) log={path}')
check('[kld-hwsim] svc: simulated missing firmware' in log, 'nofw: hwsim simulated missing firmware')
check('[kld-auto] hwsim container exited rc=0' in log, 'nofw: hwsim container exited cleanly')
check('[wiauto] wiredonly PASS' in log, 'nofw: wiredonly PASS')
ts = first_dhcp_ts(log); check(ts is not None and ts <= 1000, f'nofw: wired DHCP early (ts={ts} ms)')

# 5. late safe boot from KBOOT.CFG: no container at all
disk = make_disk('safe', BASE, True, safe=True)
res, log, path = boot('safe', disk, f'kurono.kld.auto=hwsim kurono.wiauto=wiredonly kurono.wiauto.port={PORT}', r'\[wiauto\] wiredonly PASS', 60)
check(res == 'done', f'safe run finished ({res}) log={path}')
check('[bootcfg] no EFI loader: kernel boot decision, recovery reason=0 safe=1' in log, 'safe: BootCfg late safe decision')
check('[kld-auto] safe boot: cancelled the pending KLD start' in log, 'safe: pending KLD start cancelled')
check('launching /usr/bin/kld-hwsim' not in log, 'safe: no hwsim container launched')
check('[wiauto] wiredonly PASS' in log, 'safe: wiredonly PASS')
ts = first_dhcp_ts(log); check(ts is not None and ts <= 1000, f'safe: wired DHCP early (ts={ts} ms)')

httpd.shutdown()
print('WS_TEST', 'PASS' if not fails else 'FAIL ' + '; '.join(fails))
sys.exit(0 if not fails else 1)
