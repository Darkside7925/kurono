#!/bin/bash
# fetch_fw.sh - download, verify and unpack the two inputs of gen_fw_table.py. usage: fetch_fw.sh
# <linux-firmware tag> <wireless-regdb tag> <dir> e.g. the .tar.xz is checked against kernel.org's
# sha256sums.asc (the listing's own pgp signature is not checked here), and the unpacked .tar against
# the release's detached .sign when gpg holds the signer's key (linux-firmware:
set -eu
TAG=${1:?linux-firmware tag}
RTAG=${2:?wireless-regdb tag}
DIR=${3:?work dir}
FWB=https://cdn.kernel.org/pub/linux/kernel/firmware
RDB=https://mirrors.edge.kernel.org/pub/software/network/wireless-regdb
RVER=$(echo "${RTAG#master-}" | tr - .)
mkdir -p "$DIR/dl" "$DIR/tree"
cd "$DIR/dl"

fetch_one() {   # base name
    local base=$1 name=$2
    [ -f "$name.tar.xz" ] || curl -fsSLO "$base/$name.tar.xz"
    curl -fsSLO "$base/$name.tar.sign"
}

verify() {      # name
    local name=$1
    [ -f "$name.tar" ] || unxz -k -c "$name.tar.xz" > "$name.tar"
    if command -v gpg >/dev/null; then
        if gpg --batch --verify "$name.tar.sign" "$name.tar" 2>&1 | grep -q "Good signature"; then
            echo "[fw] $name: pgp signature good"
        else
            echo "[fw] $name: pgp signature NOT verified (key missing or bad), see gpg output" >&2
            gpg --batch --verify "$name.tar.sign" "$name.tar" 2>&1 | tail -3 >&2 || true
        fi
    fi
}

fetch_one "$FWB" "linux-firmware-$TAG"
want=$(curl -fsSL "$FWB/sha256sums.asc" | awk -v f="linux-firmware-$TAG.tar.xz" '$2 == f {print $1}')
have=$(sha256sum "linux-firmware-$TAG.tar.xz" | cut -d' ' -f1)
[ -n "$want" ] && [ "$want" = "$have" ] || { echo "[fw] linux-firmware-$TAG.tar.xz sha256 mismatch ($have vs $want)" >&2; exit 1; }
echo "[fw] linux-firmware-$TAG.tar.xz sha256 $have matches sha256sums.asc"
verify "linux-firmware-$TAG"
tar -C "$DIR/tree" -xf "linux-firmware-$TAG.tar"

fetch_one "$RDB" "wireless-regdb-$RVER"
verify "wireless-regdb-$RVER"
tar -C "$DIR/tree" -xf "wireless-regdb-$RVER.tar"
echo "[fw] ready: $DIR/tree/linux-firmware-$TAG and $DIR/tree/wireless-regdb-$RVER"
# end
