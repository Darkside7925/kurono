# changed.py: which tests a change can touch, for "ktest --changed [BASE]". when unsure, all of them.
import os, re, subprocess

# tests that exercise a ring-3 app beyond the ones whose source names it. terminal is not listed: nearly every
# test types into it, so it means all.
APPS = {
    'mediaplayer': r'player|^sound|media', 'files': r'files|emoji_files|offscreen|swap_',
    'settings': r'settings|display_|brightness|vsync|ask_switch|admin_|swap_', 'clock': r'clockidle|hot_session',
    'texteditor': r'editor|swap_|media', 'calculator': r'$^', 'taskmgr': r'$^', 'denji': r'$^', 'camera': r'$^',
    'installer': r'$^', 'storetest': r'$^',
}
SMOKE = r'^(start|files|settings_pages|terminal|swap_app)$'
KLD = r'^(wifistall|swapdrv_|swaptouches|host_)'


def pick(tree, base, tests, states):
    """(names to run or None for all, lines that say why)"""
    git = ['git', '-C', tree, '-c', 'core.filemode=false']
    out = subprocess.run(git + ['diff', '--name-only', '--no-renames', base, '--'], capture_output=True, text=True)
    if out.returncode:
        raise SystemExit('ktest --changed: ' + out.stderr.strip())
    new = subprocess.run(git + ['ls-files', '--others', '--exclude-standard', '--', 'src', 'kld', 'tools'], capture_output=True, text=True).stdout
    files = sorted(set(out.stdout.split()) | set(new.split()))
    files = [f for f in files if '__pycache__' not in f and not f.startswith('tools/ktest/web/swap/')]
    why, got, built = [], set(), []

    def modfile(n):
        return tests[n][0].__file__

    def match(rx):
        return {n for n in tests if re.search(rx, n)}

    def users(word):
        """tests whose file says the word, and the tests of states that say it"""
        st = {s for s, v in states.items() if word in repr({k: x for k, x in v.items() if k != 'setup'})}
        return {n for n, (m, _) in tests.items() if word in open(m.__file__).read() or getattr(m, 'STATE', None) in st}

    def everything(f, reason):
        why.append('%s: %s, so all tests' % (f, reason))
        return None, why

    for f in files:
        if f.endswith('.md') or f.split('/')[0] in ('docs', 'scratchpad', 'licenses'):
            why.append('%s: no test' % f)
        elif f.startswith('tools/ktest/tests/') or f.startswith('tools/ktest/web/') or f.startswith('tools/ktest/data/'):
            name = os.path.basename(f)
            word = name[:-3] if name.endswith('.py') else name
            hit = {n for n in tests if os.path.basename(modfile(n)) == name} | users(word)
            if not hit:
                return everything(f, 'no test says it uses it')
            got |= hit
        elif f.startswith('tools/swap/'):
            got |= match(r'swap|hot')
        elif f.startswith('tools/debugmode/'):
            got |= match(r'debugmode')
        elif f.startswith('src/hotswap/'):
            got |= match(r'^(hot|swap)')
        elif f.startswith(('src/', 'kld/')):
            built.append(f)
        else:
            return everything(f, 'not a file the choice knows')
        got |= {n for n in tests if n.startswith('host_') and f in getattr(tests[n][0], 'CASES', {}).__repr__()}

    for f in built:
        r = subprocess.run(['bash', tree + '/tools/swap/touches.sh', f], capture_output=True, text=True)
        lines = r.stdout.split('\n')
        if r.returncode or not any(lines):
            return everything(f, 'touches.sh did not answer')
        for l in filter(None, lines):
            kind = l.split()[0]
            if kind == 'nothing':
                why.append('%s: no test' % f)
            elif kind == 'driver':
                got |= match(KLD)
            elif kind == 'app' and l.split()[1] in APPS:
                app = l.split()[1]
                hit = match(APPS[app]) | (users(app) if app != 'settings' else set()) | {n for n, (m, _) in tests.items() if getattr(m, 'STATE', None) == 'r3off'}
                got |= hit | match(SMOKE)
            else:
                return everything(f, 'part of the kernel' if kind == 'kernel' else 'an app with no test list (%s)' % l)
    why.append('%d changed file(s) since %s' % (len(files), base))
    return [n for n in tests if n in got], why
