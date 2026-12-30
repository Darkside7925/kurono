#!/usr/bin/env python3
# ff_native.py WORK LIB_OUT KCASTD_SRC PAGE: the real firefox (alpine root) headless in a chroot, the real kcastd on a
# private bus with a fake kernel behind it, a page driven over marionette. run inside `unshare -m`.
import http.server, json, os, shutil, signal, socket, subprocess, sys, threading, time, base64
work, out, page, root = sys.argv[1:5]
procs = []
os.makedirs(work, exist_ok=True)
m = work + '/root'
def sh(*a): subprocess.run(a, check=True)
for d in ('up', 'wk', 'root'): os.makedirs(work + '/' + d, exist_ok=True)
sh('mount', '-t', 'overlay', 'overlay', '-o', 'lowerdir=%s,upperdir=%s/up,workdir=%s/wk' % (root, work, work), m)
for d in ('dev', 'proc', 'sys'): os.makedirs(m + '/' + d, exist_ok=True); sh('mount', '--rbind', '/' + d, m + '/' + d)
os.makedirs(m + '/tmp/run', exist_ok=True); os.chmod(m + '/tmp/run', 0o700)
shutil.copy(out + '/libpipewire-0.3.so.0', m + '/usr/lib/libpipewire-0.3.so.0')
for f in ('fakecast', 'kcastd_test'): shutil.copy(out + '/' + f, m + '/' + f)
ring = '/dev/shm/kpw_ff_ring'
env = {'HOME': '/tmp', 'PATH': '/usr/bin:/bin', 'XDG_RUNTIME_DIR': '/tmp/run', 'DBUS_SESSION_BUS_ADDRESS': 'unix:path=/tmp/run/bus',
       'XDG_SESSION_TYPE': 'wayland', 'WAYLAND_DISPLAY': 'wayland-0', 'KPW_FAKE_RING': ring, 'KPW_DEBUG': '1', 'MOZ_HEADLESS': '1',
       'MOZ_DISABLE_CONTENT_SANDBOX': '1', 'LD_LIBRARY_PATH': '/usr/lib', 'MOZ_LOG': 'webrtc_trace:4,MediaManager:4', 'MOZ_CRASHREPORTER_DISABLE': '1',
       'FAKE_W': os.environ.get('FAKE_W', '1280'), 'FAKE_H': os.environ.get('FAKE_H', '720'), 'FAKE_END': os.environ.get('FAKE_END', '0'), 'FAKE_RESIZE': os.environ.get('FAKE_RESIZE', '0')}
try: os.unlink(m + '/tmp/run/bus')
except FileNotFoundError: pass
conf = work + '/bus.conf'
open(conf, 'w').write('<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN" "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd"><busconfig><type>session</type><listen>unix:path=%s/tmp/run/bus</listen><auth>EXTERNAL</auth><policy context="default"><allow send_destination="*" eavesdrop="true"/><allow eavesdrop="true"/><allow own="*"/></policy></busconfig>' % m)
procs.append(subprocess.Popen(['dbus-daemon', '--nofork', '--config-file=' + conf]))
time.sleep(0.5)
procs.append(subprocess.Popen(['/usr/sbin/chroot', m, '/kcastd_test'], env=env, stderr=open(work + '/kcastd.log', 'w')))
result = {}
class H(http.server.BaseHTTPRequestHandler):
    def do_GET(s):
        b = open(page, 'rb').read(); s.send_response(200); s.send_header('Content-Type', 'text/html'); s.end_headers(); s.wfile.write(b)
    def do_POST(s):
        result['r'] = json.loads(s.rfile.read(int(s.headers['Content-Length']))); s.send_response(200); s.end_headers()
    def log_message(s, *a): pass
srv = http.server.ThreadingHTTPServer(('127.0.0.1', 8097), H); threading.Thread(target=srv.serve_forever, daemon=True).start()
prof = m + '/tmp/prof'; shutil.rmtree(prof, ignore_errors=True); os.makedirs(prof)
open(prof + '/user.js', 'w').write('\n'.join('user_pref("%s", %s);' % (k, json.dumps(v)) for k, v in {
    'media.navigator.permission.disabled': True, 'media.webrtc.capture.allow-pipewire': True, 'media.webrtc.camera.allow-pipewire': False, 'marionette.port': 2838,
    'browser.shell.checkDefaultBrowser': False, 'datareporting.policy.dataSubmissionEnabled': False, 'app.update.enabled': False,
    'browser.startup.homepage_override.mstone': 'ignore', 'media.peerconnection.ice.loopback': True, 'media.peerconnection.ice.obfuscate_host_addresses': False}.items()))
procs.append(subprocess.Popen(['/usr/sbin/chroot', m, '/usr/lib/firefox-esr/firefox-esr', '--marionette', '--no-remote', '--profile', '/tmp/prof'], env=env, stdout=open(work + '/ff.log', 'w'), stderr=subprocess.STDOUT))
class M:
    def __init__(s):
        for _ in range(300):
            try: s.c = socket.create_connection(('127.0.0.1', 2838), 2); break
            except OSError: time.sleep(0.2)
        s.c.settimeout(90); s.n = 0; s.b = b''; s.rd()
    def rd(s):
        while b':' not in s.b: s.b += s.c.recv(65536)
        n, r = s.b.split(b':', 1); n = int(n)
        while len(r) < n: r += s.c.recv(65536)
        s.b = r[n:]; return json.loads(r[:n])
    def __call__(s, name, **p):
        s.n += 1; d = json.dumps([0, s.n, name, p]).encode(); s.c.sendall(b'%d:%s' % (len(d), d)); r = s.rd()
        if r[2]: raise RuntimeError(r[2])
        return r[3]
rc = 1
try:
    f = M(); f('WebDriver:NewSession', capabilities={})
    f('WebDriver:Navigate', url='http://127.0.0.1:8097/' + os.environ.get('HASH', ''))
    e = f('WebDriver:FindElement', using='css selector', value='#b')['value']
    f('WebDriver:ElementClick', id=list(e.values())[0])
    t = time.time(); shot = False
    while time.time() - t < 60 and 'r' not in result:
        time.sleep(0.5)
        if time.time() - t > 14 and not shot:
            shot = True; open(work + '/shot.png', 'wb').write(base64.b64decode(f('WebDriver:TakeScreenshot', full=False)['value']))
    print('R =', json.dumps(result.get('r') or f('WebDriver:ExecuteScript', script='return window.wrappedJSObject?window.wrappedJSObject.R:window.R', args=[])['value']))
    if os.environ.get('FAKE_END', '0') != '0': time.sleep(1); print('later:', f('WebDriver:ExecuteScript', script='return document.getElementById("s").textContent', args=[])['value'])
    time.sleep(1); rc = 0
    f('Marionette:Quit', flags=['eForceQuit'])
except Exception as x: print('failed:', repr(x))
finally:
    time.sleep(1)
    for p in procs[::-1]:
        if p.poll() is None: p.terminate()
    time.sleep(1)
    for p in procs: p.poll() is None and p.kill()
    print(open(work + '/kcastd.log').read()[-1500:])
sys.exit(rc)
