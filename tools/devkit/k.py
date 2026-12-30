#!/usr/bin/env python3
"""k: short answers about a source tree (definitions, callers, flags, history).
Works in any clone; keeps its own symbol cache fresh on every call. Read only."""
import bisect, hashlib, json, os, pickle, re, subprocess, sys

CODE = ('.c', '.cpp', '.h', '.inc', '.hpp', '.cc')
TEXT = CODE + ('.md', '.py', '.sh', '.asm', '.S', '.ld', '.cfg', '.txt', '.mk', '.manifest', '.conf')
CAP = 60
CACHE = os.environ.get('K_CACHE') or os.path.expanduser('~/.cache/k')


def git(*a):
    return subprocess.run(['git', '-C', ROOT, *a], capture_output=True, text=True, errors='replace').stdout


def read(p):
    try:
        with open(os.path.join(ROOT, p), errors='replace') as f:
            return f.read().split('\n')
    except OSError:
        return []


def listing():
    out = []
    for p in git('ls-files', '-co', '--exclude-standard').split('\n'):
        if not (p.endswith(TEXT) or os.path.basename(p) == 'Makefile'):
            continue
        try:
            st = os.stat(os.path.join(ROOT, p))
        except OSError:
            continue
        if st.st_size < 2_000_000:
            out.append((p, (st.st_mtime_ns, st.st_size)))
    return out


def index():
    """path -> [(name, kind, scope, start, end, signature)], ctags run only on changed files."""
    os.makedirs(CACHE, exist_ok=True)
    cf = os.path.join(CACHE, hashlib.sha1(ROOT.encode()).hexdigest()[:16])
    try:
        with open(cf, 'rb') as f:
            old = pickle.load(f)
    except Exception:
        old = {}
    new, todo = {}, []
    for p, key in FILES:
        if not p.endswith(CODE):
            continue
        if p in old and old[p][0] == key:
            new[p] = old[p]
        else:
            new[p] = (key, [])
            todo.append(p)
    if todo:
        r = subprocess.run(['ctags', '--output-format=json', '--fields=+neKsS', '--kinds-C++=+p', '--kinds-C=+p',
                            '--langmap=C++:+.inc', '--languages=C,C++', '-f', '-', '-L', '-'],
                           cwd=ROOT, input='\n'.join(todo), capture_output=True, text=True, errors='replace')
        for line in r.stdout.split('\n'):
            if not line.startswith('{'):
                continue
            t = json.loads(line)
            if t.get('path') in new:
                new[t['path']][1].append((t.get('name'), t.get('kind'), t.get('scope', ''), t.get('line', 0),
                                          t.get('end', t.get('line', 0)), t.get('signature', '')))
    if todo or len(new) != len(old):
        tmp = cf + '.%d' % os.getpid()
        with open(tmp, 'wb') as f:
            pickle.dump(new, f)
        os.replace(tmp, cf)
    return {p: v[1] for p, v in new.items()}


FUNCS = {}


def clean(sc, n):
    sc = '::'.join(x for x in sc.split('::') if x and not x.startswith('__anon'))
    return (sc + '::' if sc else '') + n


def funcs(p):
    if p not in FUNCS:
        FUNCS[p] = sorted((s, e, clean(sc, n)) for n, k, sc, s, e, _ in TAGS.get(p, []) if k == 'function' and not n.startswith('__anon'))
    return FUNCS[p]


def enclosing(p, line):
    f = funcs(p)
    i = bisect.bisect_right(f, (line, 1 << 30, '\x7f'))
    best = None
    for s, e, n in f[max(0, i - 40):i]:
        if s <= line <= e and (best is None or s >= best[0]):
            best = (s, e, n)
    return best[2] if best else '-'


MASK = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])\'', re.S)


def masked(lines):
    return MASK.sub(lambda m: re.sub(r'[^\n]', ' ', m.group(0)), '\n'.join(lines)).split('\n')


def comment_above(lines, start, n=8):
    out, i = [], start - 2
    while i >= 0 and len(out) < n and lines[i].lstrip().startswith(('//', '/*', '*')):
        out.append(lines[i].strip())
        i -= 1
    return out[::-1]


def find_defs(name, path=None):
    scope = None
    if '::' in name:
        scope, name = name.rsplit('::', 1)
    hits = []
    for p, tags in TAGS.items():
        if path and path not in p:
            continue
        for n, k, sc, s, e, sig in tags:
            if n == name and (scope is None or sc.endswith(scope)):
                hits.append((p, k, sc, s, e, sig))
    hits = [(p, k, clean(sc, '')[:-2], s, e, sig) for p, k, sc, s, e, sig in hits]
    real = [h for h in hits if h[1] not in ('prototype', 'externvar')]
    return sorted(real or hits, key=lambda h: ('third_party' in h[0], h[1] != 'function', h[0]))


def cmd_def(a):
    hits = find_defs(a[0], a[1] if len(a) > 1 else None)
    if not hits:
        print('no definition tagged; try: k grep %s' % a[0])
    for i, (p, k, sc, s, e, sig) in enumerate(hits[:8]):
        L = read(p)
        print('%s:%d-%d %s %s%s%s' % (p, s, e, k, sc + '::' if sc else '', a[0].rsplit('::', 1)[-1], sig[:120]))
        if i >= 3:
            continue
        for c in comment_above(L, s):
            print('  ' + c)
        n = e - s + 1
        show = n if n <= 90 else 30
        for j in range(s, s + show):
            print('%d\t%s' % (j, L[j - 1]))
        if n > show:
            print('... %d more lines. Search inside: k in %s REGEX ; or: k lines %s FROM TO' % (n - show, a[0], p))
    if len(hits) > 8:
        print('+%d more definitions' % (len(hits) - 8))


def cmd_lines(a):
    L = read(a[0])
    s, e = int(a[1]), min(int(a[2]), len(L))
    print('in %s' % enclosing(a[0], s))
    for j in range(s, min(e, s + 199) + 1):
        print('%d\t%s' % (j, L[j - 1]))


def cmd_in(a):
    name, pat = a[0], re.compile(a[1])
    ctx = int(a[2]) if len(a) > 2 else 0
    for p, k, sc, s, e, sig in [h for h in find_defs(name) if h[1] in ('function', 'struct', 'class')][:4]:
        L = read(p)
        hits = [j for j in range(s, e + 1) if pat.search(L[j - 1])]
        print('%s:%d-%d: %d matching lines' % (p, s, e, len(hits)))
        shown = set()
        for j in hits[:CAP]:
            for x in range(max(s, j - ctx), min(e, j + ctx) + 1):
                if x not in shown:
                    shown.add(x)
                    print('%d\t%s' % (x, L[x - 1].rstrip()[:160]))


def cmd_callers(a):
    name = a[0]
    scope = None
    if '::' in name:
        scope, name = name.rsplit('::', 1)
    word = re.compile(r'\b%s\b' % re.escape(name))
    decl = {(p, s) for p, t in TAGS.items() for n, k, sc, s, e, _ in t if n == name and k in ('function', 'prototype')}
    calls, refs = {}, {}
    members, qualified = [], 0
    for p, tags in TAGS.items():
        L = read(p)
        if not any(name in x for x in L):
            continue
        M = masked(L)
        for i, x in enumerate(M, 1):
            for m in word.finditer(x):
                if (p, i) in decl:
                    continue
                q = re.search(r'(\w+)::$', x[:m.start()])
                if scope:
                    last = scope.rsplit('::', 1)[-1]
                    if q and q.group(1) != last:
                        continue
                    if q:
                        qualified += 1
                    elif re.search(r'(\.|->)\s*$', x[:m.start()]):
                        members.append((p, i))
                        continue
                    elif not (last + '::') in enclosing(p, i):
                        continue
                d = calls if re.match(r'\s*(<[^<>()]*>)?\s*\(', x[m.end():]) else refs
                v = d.setdefault((p, enclosing(p, i)), [])
                if i not in v:
                    v.append(i)
    if members and not qualified:   # an instance method: object calls are its callers
        for p, i in members:
            calls.setdefault((p, enclosing(p, i)), []).append(i)
    elif members:
        print('(%d obj.%s / ptr->%s uses of other types not counted)' % (len(members), name, name))
    for title, d in (('callers', calls), ('other references (address taken, declarations, initialisers)', refs)):
        if not d:
            continue
        print('%s of %s: %d functions/places' % (title, a[0], len(d)))
        last = None
        for (p, f), v in sorted(d.items())[:CAP * 2]:
            if p != last:
                print(p)
                last = p
            print('  %s :%s' % (f, ','.join(map(str, v[:6])) + (' +%d' % (len(v) - 6) if len(v) > 6 else '')))
        if len(d) > CAP * 2:
            rest = {}
            for p, f in sorted(d)[CAP * 2:]:
                rest[p] = rest.get(p, 0) + 1
            print('not shown (%d): ' % (len(d) - CAP * 2) + ', '.join('%s(%d)' % kv for kv in rest.items()))
    if not calls and not refs:
        print('no uses found')


def search(rx, under=''):
    for p, _ in FILES:
        if under and under not in p:
            continue
        L = read(p)
        for i, x in enumerate(L, 1):
            if rx.search(x):
                yield p, i, x, L


def rank(h):
    p = h[0]
    return (p.endswith(('.md', '.txt')), 'third_party' in p or p.startswith('tools/'), not p.startswith(('src/', 'kld/')), p, h[1])


def cmd_grep(a):
    hits = sorted(search(re.compile(a[0]), a[1] if len(a) > 1 else ''), key=rank)
    print('%d hits in %d files' % (len(hits), len({h[0] for h in hits})))
    for p, i, x, _ in hits[:CAP]:
        f = enclosing(p, i) if p.endswith(CODE) else '-'
        print('%s:%d%s %s' % (p, i, '' if f == '-' else ' [%s]' % f, x.strip()[:150]))
    if len(hits) > CAP:
        rest = {}
        for h in hits[CAP:]:
            rest[h[0]] = rest.get(h[0], 0) + 1
        print('not shown: ' + ', '.join('%s(%d)' % kv for kv in sorted(rest.items(), key=lambda kv: -kv[1])[:15]))


def cmd_outline(a):
    for p in [p for p in TAGS if p == a[0] or p.endswith('/' + a[0])][:3]:
        rx = re.compile(a[1], re.I) if len(a) > 1 else None
        rows = [(s, e, k, (sc + '::' if sc else '') + n) for n, k, sc, s, e, _ in TAGS[p] if k in ('function', 'struct', 'class', 'enum') and not n.startswith('__anon')]
        rows = sorted(r for r in rows if not rx or rx.search(r[3]))
        print('%s: %d lines, %d symbols' % (p, len(read(p)), len(rows)))
        for s, e, k, n in rows[:150]:
            print('%d-%d %s%s' % (s, e, '' if k == 'function' else k + ' ', n))
        if len(rows) > 150:
            print('... %d more; give a name filter: k outline %s REGEX' % (len(rows) - 150, a[0]))


def doc_hits(words, limit):
    rx = [re.compile(re.escape(w), re.I) for w in words]
    out = []
    docs = sorted((p for p, _ in FILES if p.endswith('.md')), key=lambda p: (p != 'CLAUDE.md', not p.endswith('LOCK_ORDER.md'), p))
    for p in docs:
        L = read(p)
        i = 0
        while i < len(L) and len(out) < limit:
            # a table row or a list item stands alone, other text is a paragraph
            j = i + 1
            if not L[i].startswith('|'):
                while j < len(L) and L[j].strip() and not L[j].startswith(('|', '- ', '#')):
                    j += 1
            block = ' '.join(x.strip() for x in L[i:j])
            if block and all(r.search(block) for r in rx):
                at = rx[0].search(block).start()
                out.append('%s:%d %s' % (p, i + 1, block[max(0, at - 200):at + 500]))
            i = j
    return out


def cmd_doc(a):
    out = doc_hits(a, 12)
    print('\n'.join(out) if out else 'no passage holds all of: %s' % ' '.join(a))


def cmd_flag(a):
    hits = sorted(search(re.compile(re.escape(a[0]))), key=rank)
    code = [h for h in hits if not h[0].endswith(('.md', '.txt'))]
    print('%d code hits' % len(code))
    last = ('', -9)
    for p, i, x, L in code[:14]:
        if p == last[0] and i - last[1] <= 3:
            continue
        last = (p, i)
        print('%s:%d [%s]' % (p, i, enclosing(p, i) if p.endswith(CODE) else '-'))
        for j in range(max(1, i - 2), min(len(L), i + 2) + 1):
            print('  %d\t%s' % (j, L[j - 1].strip()[:150]))
    print('\n'.join(doc_hits([a[0]], 6)))


def show_log(args):
    out = git('log', '--no-merges', '--date=short', '--format=@%h %ad %s%n%b', *args)
    n = 0
    for c in out.split('\n@'):
        lines = [x for x in c.lstrip('@').split('\n') if x.strip() and not x.startswith(('Co-Authored', 'Claude-Session'))]
        if not lines or not re.match(r'[0-9a-f]{7,} ', lines[0]):
            continue
        n += 1
        print(lines[0])
        for x in lines[1:5]:
            print('    ' + x[:200])
    if not n:
        print('no commits found')


def cmd_why(a):
    if a[0] == '-S':
        print('commits that added or removed %r:' % a[1])
        show_log(['-n', '8', '-S', a[1], '--', *(a[2:] or ['src', 'kld', 'tools'])])
        return
    for p, k, sc, s, e, sig in find_defs(a[0], a[1] if len(a) > 1 else None)[:2]:
        L = read(p)
        print('%s:%d-%d comments:' % (p, s, e))
        notes = comment_above(L, s, 12) + ['%d: %s' % (j, L[j - 1].strip()) for j in range(s, e + 1) if '//' in L[j - 1] and not L[j - 1].count('"') % 2]
        for x in notes[:30]:
            print('  ' + x[:170])
        if len(notes) > 30:
            print('  ... %d more comment lines (k in %s //)' % (len(notes) - 30, a[0]))
        print('commits that changed these lines:')
        show_log(['-n', '8', '-s', '-L', '%d,%d:%s' % (s, e, p)])
    for x in doc_hits([a[0].rsplit('::', 1)[-1]], 5):
        print(x)


def cmd_show(a):
    print(git('show', '--stat', '--date=short', '--format=%h %ad %s%n%n%b', a[0])[:3000])
    if len(a) > 1:
        print(git('show', '--format=', a[0], '--', *a[1:])[:6000])


def cmd_inc(a):
    base = os.path.basename(a[0])
    inc = {}
    rx = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]')
    for p, _ in FILES:
        if p.endswith(CODE + ('.asm', '.S')):
            for x in read(p):
                m = rx.match(x)
                if m:
                    inc.setdefault(os.path.basename(m.group(1)), []).append((p, m.group(1)))
    def direct(h):
        b = os.path.basename(h)
        return {p for p, t in inc.get(b, []) if '/' not in t or h.endswith(t.lstrip('./')) or '..' in t}
    starts = [p for p, _ in FILES if p == a[0] or p.endswith('/' + a[0])] or [a[0]]
    for start in starts[:3]:
        first = direct(start)
        seen, todo = set(), list(first)
        while todo:
            p = todo.pop()
            if p in seen:
                continue
            seen.add(p)
            if p.endswith(('.h', '.hpp', '.inc')):
                todo += direct(p)
        units = sorted(p for p in seen if p.endswith(('.c', '.cpp', '.cc', '.asm', '.S')))
        hdrs = sorted(seen - set(units))
        print('%s: included directly by %d files; %d headers and %d compiled files depend on it' % (start, len(first), len(hdrs), len(units)))
        if hdrs:
            print('via headers: ' + ' '.join(hdrs))
        print('compiled files (delete their .o after a layout change): ' + ' '.join(units))
    if base != a[0] and not starts:
        print('no such file')


HELP = """k: short answers about this source tree. Run inside a clone.
 k def NAME [path]         definition and body only (long bodies cut)
 k in FUNC REGEX [ctx]     matching lines inside one function (for huge functions)
 k lines FILE FROM TO      a line range, with the function it is in
 k callers NAME            who calls it, by enclosing function (also Class::name)
 k grep REGEX [path]       search, each hit labelled with its function (code, docs, Makefile)
 k outline FILE [REGEX]    functions and structs with line ranges
 k flag TEXT               boot flag or log tag: code around it plus its doc rows
 k doc WORD [WORD..]       passages of CLAUDE.md, LOCK_ORDER.md, notes holding all words
 k why NAME [path]         comments and the commits that changed those lines
 k why -S TEXT [path]      commits that added or removed TEXT
 k show COMMIT [path]      commit message and files (diff for a path)
 k inc HEADER              every file that includes it, also through other headers"""

if __name__ == '__main__':
    argv = sys.argv[1:]
    cmds = {k[4:]: v for k, v in globals().items() if k.startswith('cmd_')}
    if not argv or argv[0] not in cmds or len(argv) < 2:
        print(HELP)
        sys.exit(0 if not argv or argv[0] in ('help', '-h', '--help') else 2)
    ROOT = subprocess.run(['git', 'rev-parse', '--show-toplevel'], capture_output=True, text=True).stdout.strip()
    if not ROOT:
        sys.exit('k: not inside a git clone')
    FILES = listing()
    TAGS = index()
    try:
        cmds[argv[0]](argv[1:])
    except BrokenPipeError:
        pass
