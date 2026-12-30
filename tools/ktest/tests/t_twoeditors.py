# a second text editor started beside a running one must not stop every other program
import os, re, sys
sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
from klib import Bad, NotRun
from t_maplag import build


def test(t):
    """programs go on while a second and a third copy of the text editor start"""
    m = t.m
    build(t)
    env = 'HOME=/home/user XDG_RUNTIME_DIR=/system/run/user/1000 WAYLAND_DISPLAY=wayland-0 KUI_THEME=/system/run/kui/theme'
    mark = m.mark()
    m.type('k sh -c "wget -qO /tmp/ml http://10.0.2.100:%s/maplag; chmod +x /tmp/ml; ls -l /system/apps/texteditor"\n' % os.environ.get('KTEST_WEBPORT', '8500'))
    m.expect(r'@@end', 30, 'no answer', after=mark)
    # one line for all of it: the editor takes the keys as soon as it is there
    mark = m.mark()
    m.type('(/tmp/ml beat 24 2>&1 | sed s/^/@@/ >/dev/kmsg) & (kos app launch texteditor >/dev/null 2>&1 &); sleep 6; for i in 1 2; do (%s KUI_PROBE=/tmp/pf$i /system/apps/texteditor; echo @@probe $i rc=$? >/dev/kmsg) & sleep 4; done; (%s /system/apps/texteditor; echo @@third rc=$? >/dev/kmsg) &\n' % (env, env))
    r = m.expect(r'@@maplag beat worst_ms=([\d.]+)[^\n]*', 60, 'no result', after=mark)
    t.note = r.group(0)[2:] + '; ' + ' '.join(re.findall(r'probe \d rc=\d+|third rc=\d+', m.text()[mark:]))
    print(t.note)
    if 'probe 2' not in t.note:
        raise NotRun('the second editor did not start: ' + t.note)
    if float(r.group(1)) > 1000:
        raise Bad(t.note)


STATE, BUDGET = 'noask', 120
