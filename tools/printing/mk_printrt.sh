#!/bin/sh
# PRINTRT.TAR: alpine's libcups (for firefox and other linux programs) and
# pdftoppm (turns pdf into raster for printers without pdf). unpacked into /system on
# first use. every package is pinned by sha256 in printrt.lock.
#   mk_printrt.sh                    build tools/printing/PRINTRT.TAR from the lock
#   mk_printrt.sh OUT.TAR            build OUT.TAR instead
#   mk_printrt.sh --lock             resolve the current versions and write the lock
# make pack copies tools/printing/PRINTRT.TAR to build/pack when it exists; make
# itself never downloads anything. see README.md.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
base=${ALPINE_MIRROR:-https://dl-cdn.alpinelinux.org/alpine/v3.23}
cache=${PRINTRT_CACHE:-$here/.cache}
mkdir -p "$cache"

if [ "${1:-}" = --lock ]; then
    for r in main community; do
        curl -fsS "$base/$r/x86_64/APKINDEX.tar.gz" | tar xzOf - APKINDEX > "$cache/index.$r"
    done
    python3 -I - "$cache" > "$cache/want" <<'P'
import sys, re
pk, prov = {}, {}
for repo in ('main', 'community'):
    for blk in open(sys.argv[1] + '/index.' + repo, encoding='utf-8').read().split('\n\n'):
        f = dict(l.split(':', 1) for l in blk.split('\n') if ':' in l)
        if 'P' not in f: continue
        f['repo'] = repo
        pk.setdefault(f['P'], f)
        for p in [f['P']] + f.get('p', '').split():
            prov.setdefault(re.split('[=<>~]', p)[0], f['P'])
done, todo = [], ['cups-libs', 'poppler-utils']
while todo:
    n = todo.pop(0)
    if n in done or n in ('musl', 'busybox', 'busybox-binsh'): continue
    done.append(n)
    for d in pk[n].get('D', '').split():
        if d[0] == '!': continue
        d = re.split('[=<>~]', d)[0]
        if d.startswith('/') or d == 'so:libc.musl-x86_64.so.1': continue
        todo.append(prov[d])
for n in sorted(done):
    print(pk[n]['repo'], n + '-' + pk[n]['V'] + '.apk')
P
    : > "$here/printrt.lock"
    while read -r repo file; do
        curl -fsS -o "$cache/$file" "$base/$repo/x86_64/$file"
        echo "$repo $file $(sha256sum "$cache/$file" | cut -c1-64)" >> "$here/printrt.lock"
    done < "$cache/want"
    # gtk itself comes with the program: only its cups print backend is taken
    for r in main community; do [ "$r" = main ] && g=$(awk '/^P:gtk\+3.0$/{f=1} f&&/^V:/{print substr($0,3); exit}' "$cache/index.$r"); done
    curl -fsS -o "$cache/gtk+3.0-$g.apk" "$base/main/x86_64/gtk+3.0-$g.apk"
    echo "main gtk+3.0-$g.apk $(sha256sum "$cache/gtk+3.0-$g.apk" | cut -c1-64)" >> "$here/printrt.lock"
    echo "locked $(wc -l < "$here/printrt.lock") packages"
    exit 0
fi

out=${1:-$here/PRINTRT.TAR}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir -p "$work/root" "$work/tar/lib/print/bin" "$work/tar/lib/print/lib"
while read -r repo file sum; do
    [ -f "$cache/$file" ] || curl -fsS -o "$cache/$file" "$base/$repo/x86_64/$file"
    echo "$sum  $cache/$file" | sha256sum -c --quiet
    only=
    case $file in gtk+3.0-*) only=usr/lib/gtk-3.0/3.0.0/printbackends/libprintbackend-cups.so ;; esac
    tar xzf "$cache/$file" -C "$work/root" $only 2>/dev/null || { echo "cannot unpack $file" >&2; exit 1; }
done < "$here/printrt.lock"
# libraries as their soname files, no links: the kernel's unpacker writes plain files
for f in "$work"/root/usr/lib/lib*.so* "$work"/root/lib/lib*.so*; do
    [ -f "$f" ] && [ ! -L "$f" ] || continue
    n=$(readelf -d "$f" | sed -n 's/.*(SONAME).*\[\(.*\)\].*/\1/p')
    cp "$f" "$work/tar/lib/print/lib/${n:-$(basename "$f")}"
done
# libcups and what it pulls in also sit where every program looks
need() {
    [ -f "$work/tar/lib/$1" ] && return 0
    [ -f "$work/tar/lib/print/lib/$1" ] || return 0
    cp "$work/tar/lib/print/lib/$1" "$work/tar/lib/$1"
    for d in $(readelf -d "$work/tar/lib/$1" | sed -n 's/.*(NEEDED).*\[\(.*\)\].*/\1/p'); do need "$d"; done
}
need libcups.so.2
# gtk programs (firefox prints through gtk) find cups printers with this module
mkdir -p "$work/tar/lib/gtk-3.0/3.0.0/printbackends"
cp "$work/root/usr/lib/gtk-3.0/3.0.0/printbackends/libprintbackend-cups.so" "$work/tar/lib/gtk-3.0/3.0.0/printbackends/"
for b in pdftoppm pdfinfo; do cp "$work/root/usr/bin/$b" "$work/tar/lib/print/bin/"; done
tar -C "$work/tar" --format=ustar --owner=0 --group=0 --sort=name -cf "$out" lib
echo "$out $(du -h "$out" | cut -f1)"
