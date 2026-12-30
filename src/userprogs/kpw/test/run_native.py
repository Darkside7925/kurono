#!/usr/bin/env python3
# run_native.py OUTDIR: the library against a fake kernel, no vm.
import os, socket, subprocess, sys
out = sys.argv[1]
def case(name, w, h, secs, rs=0, end=0, fps=0, wrap=()):
    a, b = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    ring = '/dev/shm/kpw_ring_%d' % os.getpid()
    srv = subprocess.Popen([out + '/fakecast', str(a.fileno()), ring, str(w), str(h), str(rs), str(end)], pass_fds=[a.fileno()], stderr=subprocess.PIPE, text=True)
    a.close()
    while not os.path.exists(ring) or os.path.getsize(ring) < 5000: pass
    env = dict(os.environ, KPW_FAKE_RING=ring, LD_LIBRARY_PATH=out, KPW_DEBUG=os.environ.get('KPW_DEBUG', ''))
    p = subprocess.run([*wrap, out + '/pwtest', str(b.fileno()), '7', str(secs)] + ([str(fps)] if fps else []), pass_fds=[b.fileno()], env=env, capture_output=True, text=True, timeout=120)
    b.close()
    e = srv.communicate(timeout=10)[1]
    os.unlink(ring)
    print('==', name, 'exit', p.returncode); print(p.stdout + p.stderr + e)
    return p.returncode == 0
ok = [case('plain 1280x720', 1280, 720, 4), case('2560x1600', 2560, 1600, 4), case('resize', 1280, 720, 4, rs=100), case('ended', 1280, 720, 6, end=120), case('fps change to 15', 1280, 720, 6, fps=15)]
print('ALL PASS' if all(ok) else 'FAILED', ok)
