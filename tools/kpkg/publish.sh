#!/bin/bash
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=${KPKG_OUT:-$HOME/kw/imggen/tmp/kpkg/out}
KEY=${KPKG_SIGNING_KEY:-$HOME/kpkg-signing/kpkg-ed25519.pem}
PUB=""; DEST=""; SERIAL=""; DRY=0; BUILD=1; PRUNE=0; PAGE=0
while [ $# -gt 0 ]; do
  case $1 in
    --dest) DEST=$2; shift 2;;
    --out) OUT=$2; shift 2;;
    --key) KEY=$2; shift 2;;
    --pub) PUB=$2; shift 2;;
    --serial) SERIAL=$2; shift 2;;
    --dry-run) DRY=1; shift;;
    --skip-build) BUILD=0; shift;;
    --prune-old) PRUNE=1; shift;;
    --page) PAGE=1; shift;;
    -h|--help) sed -n 2,31p "$0"; exit 0;;
    *) echo "publish.sh: unknown option $1" >&2; exit 2;;
  esac
done
[ -n "$PUB" ] || PUB=${KEY%.pem}.pub.hex
[ -f "$KEY" ] || { echo "publish.sh: signing key not found: $KEY" >&2; exit 1; }
[ -f "$PUB" ] || { echo "publish.sh: public key file not found: $PUB" >&2; exit 1; }
PUBHEX=$(tr -d ' \n' < "$PUB")
STAGE=$OUT/stage/packages
STAMP=$(date -u +%Y%m%dT%H%M%SZ)

# the key compiled into the kernel must be the one we sign with (the test key is allowed only for local dests)
KERNEL_SRC=$HERE/../../src/packages/kpkg_repo.cpp
if ! grep -q "$PUBHEX" "$KERNEL_SRC"; then
  case $DEST in *:*|"") echo "publish.sh: the public key $PUBHEX is not in kpkg_repo.cpp; clients would refuse this index" >&2; exit 1;;
  *) echo "publish.sh: note: signing with a key the kernel does not trust (test mirror)";; esac
fi

if [ $BUILD = 1 ]; then
  KPKG_OUT=$OUT python3 "$HERE/kpkg_build.py" --out "$OUT"
fi
ARGS=(--out "$OUT" --key "$KEY"); [ -n "$SERIAL" ] && ARGS+=(--serial "$SERIAL")
python3 "$HERE/kpkg_index.py" "${ARGS[@]}"
python3 "$HERE/kpkg_index.py" --out "$OUT" --verify "$PUBHEX"

# stage: index + signature + payloads that the build made (wrapped payloads already on the server are not staged)
rm -rf "$STAGE"; mkdir -p "$STAGE/pool"
cp "$OUT/index.json" "$OUT/index.json.sig" "$STAGE/"
if [ $PAGE = 1 ]; then python3 "$HERE/mkpage.py" "$OUT/index.json" "$STAGE/index.html"; fi
[ -d "$OUT/pool" ] && cp -al "$OUT/pool/." "$STAGE/pool/" 2>/dev/null || cp -a "$OUT/pool/." "$STAGE/pool/"
echo "staged in $STAGE:"; (cd "$STAGE" && find . -type f | sort | xargs ls -l | awk '{printf "  %12d %s\n",$5,$9}')

if [ -z "$DEST" ]; then echo "no --dest: nothing uploaded (the stage above is what would go out)"; exit 0; fi

case $DEST in
  *:*) REMOTE=1; HOSTPART=${DEST%%:*}; DPATH=${DEST#*:};;
  *)   REMOTE=0; DPATH=$DEST;;
esac
if [ $REMOTE = 1 ] && [ "${KPKG_DEPLOY_CONFIRM:-}" != "owner-approved" ]; then
  echo "publish.sh: $DEST is a remote destination. Deploying is the owner's decision." >&2
  echo "            re-run with KPKG_DEPLOY_CONFIRM=owner-approved once they have said so." >&2
  exit 3
fi
RE=${RSYNC_E:-ssh}
run() { if [ $REMOTE = 1 ]; then $RE "$HOSTPART" "$@"; else bash -c "$*"; fi; }
RSYNC_OPTS=(-rlt --chmod=D755,F644 --info=stats1)
[ $DRY = 1 ] && RSYNC_OPTS+=(-n -v)
RS=(rsync "${RSYNC_OPTS[@]}")
[ $REMOTE = 1 ] && RS+=(-e "$RE")
TARGET=$DEST; [ "${TARGET%/}" = "$TARGET" ] && TARGET=$TARGET/

echo "--- backup of the current index in $DEST"
if [ $DRY = 0 ]; then
  run "mkdir -p '$DPATH' && cd '$DPATH' && for f in index.json index.json.sig; do [ -f \$f ] && cp -p \$f \$f.bak.$STAMP || true; done; ls -l index.json* 2>/dev/null || true"
fi
echo "--- payloads (existing files are never overwritten)"
"${RS[@]}" --ignore-existing "$STAGE/pool/" "${TARGET}pool/"
echo "--- index"
[ $PAGE = 1 ] && "${RS[@]}" "$STAGE/index.html" "${TARGET}index.html"
"${RS[@]}" "$STAGE/index.json" "${TARGET}index.json.new"
"${RS[@]}" "$STAGE/index.json.sig" "${TARGET}index.json.sig.new"
if [ $DRY = 0 ]; then
  run "cd '$DPATH' && mv index.json.new index.json && mv index.json.sig.new index.json.sig && ls -l index.json index.json.sig"
fi
if [ $PRUNE = 1 ] && [ $DRY = 0 ]; then
  echo "--- moving the placeholder entries of the old index to old-$STAMP/"
  run "cd '$DPATH' && mkdir -p old-$STAMP && for d in zlib openssl python Packages; do [ -e \$d ] && mv \$d old-$STAMP/ || true; done; ls old-$STAMP"
fi
echo "done ($([ $DRY = 1 ] && echo dry run || echo published)) -> $DEST"
