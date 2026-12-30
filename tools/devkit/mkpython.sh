#!/bin/bash
# mkpython.sh IN.TAR OUT.TAR - put a native python3 (kwork test runs on it), ctags and the code search
# `k` (tools/devkit/k.py) into the devkit pack.
# CPython 3.13 from astral-sh/python-build-standalone, the static musl build: one file that needs no
# loader, and its standard library as one zip of compiled modules (no tests, no idle, no tk). about
# 40 MB in the pack. licences: PSF and GPL-2 (THIRD_PARTY_NOTICES.md).
set -euo pipefail
IN=$1; OUT=$2; C=${CACHE:-$(dirname "$OUT")}
REL=20261215; V=3.13.18
F=cpython-$V+$REL-x86_64-unknown-linux-musl-lto+static-full.tar.zst
H=b8d447152577bfa96ee1e2b80d90e6c34506923cd94ad7e7cc5631e358a37491
[ -f "$C/$F" ] || curl -fsSL -o "$C/$F" "https://github.com/astral-sh/python-build-standalone/releases/download/$REL/${F//+/%2B}"
echo "$H  $C/$F" | sha256sum -c - >/dev/null || { echo "bad checksum for $F" >&2; exit 1; }
CT=uctags-2026.12.26-linux-x86_64.release
CH=c23374ca9b17e21e633ccd8e640a68b74c774d292bb3ac12fa76187b176d85b6
[ -f "$C/$CT.tar.xz" ] || curl -fsSL -o "$C/$CT.tar.xz" "https://github.com/universal-ctags/ctags-nightly-build/releases/download/2026.12.26%2B2b9b312e9f2fd2cf92c15694b3a6d591d80ca297/$CT.tar.xz"
echo "$CH  $C/$CT.tar.xz" | sha256sum -c - >/dev/null || { echo "bad checksum for $CT" >&2; exit 1; }
HERE=$(cd "$(dirname "$0")" && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
mkdir "$T/x" && tar --zstd -xf "$C/$F" -C "$T/x" python/install
P=$T/x/python/install; L=$P/lib/python3.13
rm -rf "$L"/{test,idlelib,tkinter,turtledemo,ensurepip,lib-dynload,config-*,site-packages,lib2to3,pydoc_data,__phello__} "$L"/turtle.py
find "$L" -name __pycache__ -prune -exec rm -rf {} +
"$P/bin/python3.13" -I -m compileall -q -b "$L" >/dev/null
find "$L" -name '*.py' -delete
mkdir -p "$T/devkit/bin" "$T/devkit/lib/python3.13/lib-dynload"
( cd "$L" && "$P/bin/python3.13" -I - "$T/devkit/lib/python313.zip" <<'PY'
import os, sys, zipfile
with zipfile.ZipFile(sys.argv[1], 'w', zipfile.ZIP_STORED) as z:
    for d, _, fs in os.walk('.'):
        for f in sorted(fs):
            z.write(os.path.join(d, f), os.path.relpath(os.path.join(d, f), '.'))
PY
)
# python looks for this file to know that lib/ is its own
echo "# the library is ../python313.zip" > "$T/devkit/lib/python3.13/os.py.note"
cp "$P/bin/python3.13" "$T/devkit/bin/python3.13" && strip "$T/devkit/bin/python3.13"
ln -s /system/devkit/bin/python3.13 "$T/devkit/bin/python3"
tar -xf "$C/$CT.tar.xz" -C "$T/x" "$CT/bin/ctags" && cp "$T/x/$CT/bin/ctags" "$T/devkit/bin/ctags"
mkdir -p "$T/devkit/share" && cp "$HERE/k.py" "$T/devkit/share/k.py"
printf '#!/bin/sh\n# k: short answers about a source tree (tools/devkit/k.py)\nK_CACHE=${K_CACHE:-${HOME:-/home/user}/.cache/k} exec python3 -I -B /system/devkit/share/k.py "$@"\n' > "$T/devkit/bin/k"
chmod 755 "$T/devkit/bin/k"
cp "$IN" "$OUT.new"
( cd "$T" && tar --format=gnu --owner=0 --group=0 -rf "$OUT.new" devkit )
mv -f "$OUT.new" "$OUT"
du -m "$T/devkit/bin/python3.13" "$T/devkit/lib/python313.zip" "$OUT"
