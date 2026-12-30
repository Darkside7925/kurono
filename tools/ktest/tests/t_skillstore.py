# the kurono skill says where files really are on this machine
from klib import Bad


def _says(t, want, never):
    m = t.m
    mark = m.mark()
    m.type('k sh -c "claude --version >/dev/null 2>&1; grep -c STORE@@ /home/user/.claude/skills/kurono/SKILL.md; grep This.machine /home/user/.claude/skills/kurono/SKILL.md"\n')
    m.expect(r'@@end', 60, 'no answer', after=mark)
    text = m.text()[mark:]
    if want not in text or never in text or '@@0' not in text:
        raise Bad('the skill says: ' + ' | '.join(l for l in text.split('\n') if '@@' in l)[:400])


def skill_kfs(t):
    """on a machine with the kfs store the skill says so"""
    _says(t, 'files are in the KFS store', 'mounted read-write')


def health_clean(t):
    """a healthy start counts no panic"""
    m = t.m
    mark = m.mark()
    # counted in the guest: the runner takes a line with that word for a crash
    m.type('k sh -c "kcmd ksys health | grep faults | grep -c \\"PANI[C] 0\\""\n')
    r = m.expect(r'@@(\d+)[\s\S]*?@@end', 20, 'no answer', after=mark)
    if r.group(1) != '1':
        raise Bad('health counts a crash on a healthy start')


STATE, BUDGET = 'noask', 80
TESTS = {'skill_kfs': skill_kfs, 'health_clean': health_clean}
