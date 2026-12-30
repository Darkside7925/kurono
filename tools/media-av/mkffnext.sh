#!/bin/bash
# mkffnext.sh BASE_TAR FIREFOX_APK OUT_TAR LIBDIR...
# the second firefox package, any alpine firefox or firefox-esr apk: the app files come from the apk,
# the library closure from the present package (BASE_TAR, built by mkffpkg.sh). a library the new
# app needs and the base lacks is taken from the LIBDIRs (unpacked alpine packages), with what it
# needs in turn. it stops when something is still missing, symbols included (musl is Kurono's).
# the result goes on the KURONO partition as FFNEXT.TAR and is what starts then; `firefox use 140` goes back.
#
# 153.9.0-r0 (alpine edge) needs beyond the 140 package: icu-libs 78 (the full2 tar has it),
# libvpx 1.17.0-r0 (BSD-3-Clause, edge/main), scudo-malloc 23.1.8 (Apache-2.0 with LLVM exception).
set -euo pipefail
BASE=${1:?}; APK=${2:?}; OUT=${3:?}; shift 3
HERE=$(cd "$(dirname "$0")" && pwd)
MUSL=${MUSL:-$HERE/../../build/pack/MUSLLIBC.SO}
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
mkdir -p "$W/pkg" "$W/apk"
tar xf "$BASE" -C "$W/pkg"
tar xzf "$APK" -C "$W/apk" 2>/dev/null || true
APP=$(dirname "$(find "$W/apk/usr/lib" -maxdepth 2 -name libxul.so | head -1)")
[ -f "$APP/libxul.so" ] || { echo "no libxul.so in $APK"; exit 1; }
F=$W/pkg/firefox
# the old application goes, the libraries and the package's own files stay
find "$F" -mindepth 1 -maxdepth 1 ! -name lib ! -name firefox-deps.manifest -exec rm -rf {} +
cp -a "$APP"/. "$F"/
for n in firefox-esr firefox; do [ -f "$F/$n" ] && [ "$n" != firefox ] && mv -f "$F/$n" "$F/firefox"; done
rm -f "$F/firefox-bin" "$F/firefox-esr-bin"; cp "$F/firefox" "$F/firefox-bin"
python3 -I - "$F" "$MUSL" "$@" <<'PY'
import os, re, shutil, subprocess, sys
F, musl, extra = sys.argv[1], sys.argv[2], sys.argv[3:]
def run(*a): return subprocess.run(a, capture_output=True, text=True).stdout
def needed(f): return re.findall(r'\(NEEDED\).*\[(.*)\]', run('readelf', '-dW', f))
def syms(f):
    und, deff = set(), set()
    for l in run('readelf', '--dyn-syms', '-W', f).split('\n'):
        p = l.split()
        if len(p) < 8 or not p[0].endswith(':'): continue
        n = p[7].split('@')[0]
        if p[6] != 'UND': deff.add(n)
        elif p[4] != 'WEAK' and n: und.add(n)
    return und, deff
def elf(f):
    with open(f, 'rb') as h: return h.read(4) == b'\x7fELF'
have = {}
for d in [F + '/lib', F] + extra:
    for root, _, files in os.walk(d):
        for x in files:
            p = os.path.join(root, x)
            if '.so' in x and os.path.isfile(p): have.setdefault(x, p)
queue = [os.path.join(F, x) for x in os.listdir(F) if os.path.isfile(os.path.join(F, x)) and elf(os.path.join(F, x))]
seen, added, missing = {}, [], {}
while queue:
    f = queue.pop()
    if f in seen or not elf(f): continue
    seen[f] = syms(f)
    for lib in needed(f):
        if lib.startswith('libc.musl'): continue
        if lib not in have: missing.setdefault(lib, set()).add(os.path.basename(f)); continue
        p = have[lib]
        if not p.startswith(F + '/'):
            dst = F + '/lib/' + lib
            shutil.copyfile(p, dst); os.chmod(dst, 0o755); have[lib] = p = dst; added.append(lib)
        queue.append(p)
defined = syms(musl)[1].union(*[d for _, d in seen.values()])
bad = {os.path.basename(f): sorted(u - defined)[:6] for f, (u, _) in seen.items() if u - defined}
if missing or bad:
    print('missing libraries:', {k: sorted(v) for k, v in missing.items()}); print('unresolved symbols:', bad); sys.exit(1)
with open(F + '/firefox-deps.manifest', 'a') as m:
    for lib in added: m.write('/apps/firefox/lib/%s\n' % lib)
print('added libraries:', ' '.join(added) or 'none', '| elf files checked:', len(seen))
PY
grep -m1 ^Version= "$F/application.ini"
# ustar, root-owned, symlinks resolved: what pkgmgr's tar reader expects
( cd "$W/pkg" && python3 -I -c '
import tarfile,sys
def f(t): t.uid=t.gid=0; t.uname=t.gname="root"; return t
with tarfile.open(sys.argv[1],"w",format=tarfile.USTAR_FORMAT,dereference=True) as t: t.add("firefox",filter=f)
' "$OUT" )
ls -la "$OUT"
