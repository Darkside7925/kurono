#!/usr/bin/env python3
# writes kpw_stubs.c: every function the real library exports and ours does not have, as a stub that says so once and
# returns an error. usage: gen_stubs.py PIPEWIRE_SOURCE_DIR ALL_SYMBOLS OUR_SYMBOLS > kpw_stubs.c
import glob, re, sys
src, allf, ours = sys.argv[1:4]
have = set(open(ours).read().split())
want = [s for s in open(allf).read().split() if s.startswith('pw_') and s not in have]
text = ''
for f in glob.glob(src + '/src/pipewire/**/*.h', recursive=True):
    t = open(f).read()
    text += re.sub(r'/\*.*?\*/', ' ', t, flags=re.S)
text = re.sub(r'^\s*#.*$', '', text, flags=re.M)
print('// made by gen_stubs.py: what the real library has and ours does not. each one is said once and fails.')
print('#include <errno.h>\n#include <stddef.h>')
print('void kpw_missing(const char *name, int *said) __attribute__((visibility("hidden")));')
print('#define E __attribute__((visibility("default")))')
print('#define P(n) E void *n(void) { static int s; kpw_missing(#n, &s); return NULL; }')
print('#define I(n) E long n(void) { static int s; kpw_missing(#n, &s); return -ENOTSUP; }')
print('#define Z(n) E long n(void) { static int s; kpw_missing(#n, &s); return 0; }')
print('#define V(n) E void n(void) { static int s; kpw_missing(#n, &s); }')
for n in want:
    m = re.search(r'([A-Za-z_][\w \t\n]*?[\w\*][ \t\n\*]*)\b' + n + r'\s*\(', text)
    r = re.sub(r'\s+', ' ', m.group(1)) if m else ''
    if '*' in r or not r: k = 'P'
    elif re.search(r'\bvoid\b', r): k = 'V'
    elif re.search(r'\b(int|ssize_t)\b', r): k = 'I'
    else: k = 'Z'
    print('%s(%s)' % (k, n))
