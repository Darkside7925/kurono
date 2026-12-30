#!/bin/bash
set -euo pipefail
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
OUT=${1:-/mnt/sda4/kw/debian}
SZ=${2:-3072}
REL=${DEB_RELEASE:-trixie}
MIRROR=${DEB_MIRROR:-http://deb.debian.org/debian}
WORK=$OUT/work
MNT=$WORK/root
IMG=$OUT/DEBIAN.IMG.tmp

# the base system debootstrap lays down
BASE=apt,ca-certificates,iproute2,iputils-ping,isc-dhcp-client,kmod,procps,less,nano,curl,wget,e2fsprogs,busybox-static,xz-utils
# the rest: kernel + headers + compiler, desktop apps, audio, test tools. stress,
# not stress-ng: the vm hides avx (no xcr0 switching) and stress-ng picks its
# avx clones from the cpu model, so every stressor dies of sigill
PKGS="linux-image-amd64 linux-headers-amd64 build-essential dkms pciutils
      rsync file psmisc stress
      firefox-esr libavcodec61 foot mousepad wl-clipboard dbus
      fonts-dejavu-core shared-mime-info hicolor-icon-theme adwaita-icon-theme
      pulseaudio pulseaudio-utils alsa-utils libasound2-plugins
      sudo git unzip htop bash-completion usbutils openssh-client ripgrep python3
      fonts-noto-core fonts-noto-color-emoji fonts-wqy-zenhei ${DEB_EXTRA_PKGS:-}"

for t in sudo musl-gcc mkfs.ext4 e2fsck cpio xz gzip python3 dpkg-deb; do
    command -v $t >/dev/null || { echo "build_debian_guest: missing $t" >&2; exit 1; }
done
mkdir -p "$OUT" "$WORK" "$MNT"

# debootstrap: the host's, or the package unpacked into WORK (no install)
DBS=$(command -v debootstrap || true)
if [ -z "$DBS" ]; then
    if [ ! -x "$WORK/dbs/usr/sbin/debootstrap" ]; then
        ( cd "$WORK" && rm -f debootstrap_*.deb && apt-get download debootstrap >/dev/null )
        dpkg-deb -x "$WORK"/debootstrap_*.deb "$WORK/dbs"
    fi
    export DEBOOTSTRAP_DIR=$WORK/dbs/usr/share/debootstrap
    DBS=$WORK/dbs/usr/sbin/debootstrap
fi

umount_all() {
    for m in dev/pts dev proc sys; do sudo umount "$MNT/$m" 2>/dev/null || true; done
    sudo umount "$MNT" 2>/dev/null || true
}
trap umount_all EXIT INT TERM
umount_all

echo "[deb] ${SZ} MB ext4 image"
rm -f "$IMG"
truncate -s ${SZ}M "$IMG"
mkfs.ext4 -q -F -L KURONO_DEBIAN "$IMG"
sudo mount -o loop "$IMG" "$MNT"

echo "[deb] debootstrap $REL"
sudo DEBOOTSTRAP_DIR=${DEBOOTSTRAP_DIR:-} "$DBS" --variant=minbase --include=$BASE "$REL" "$MNT" "$MIRROR"

sudo mount -t proc proc "$MNT/proc"
sudo mount -t sysfs sys "$MNT/sys"
sudo mount --bind /dev "$MNT/dev"
sudo mount --bind /dev/pts "$MNT/dev/pts"
# no daemons start inside the chroot
printf '#!/bin/sh\nexit 101\n' | sudo tee "$MNT/usr/sbin/policy-rc.d" >/dev/null
sudo chmod 755 "$MNT/usr/sbin/policy-rc.d"
sudo cp /etc/resolv.conf "$MNT/etc/resolv.conf"
# contrib + non-free: nvidia-driver / firmware come from there
sudo tee "$MNT/etc/apt/sources.list" >/dev/null <<EOF
deb $MIRROR $REL main contrib non-free non-free-firmware
deb $MIRROR $REL-updates main contrib non-free non-free-firmware
deb http://security.debian.org/debian-security $REL-security main contrib non-free non-free-firmware
EOF
sudo tee "$MNT/etc/apt/apt.conf.d/90kurono" >/dev/null <<'EOF'
APT::Install-Recommends "false";
APT::Install-Suggests "false";
EOF

# no manuals, translations or changelogs in the image (150 MB); licences stay
sudo tee "$MNT/etc/dpkg/dpkg.cfg.d/90kurono-slim" >/dev/null <<'EOF'
path-exclude=/usr/share/doc/*
path-include=/usr/share/doc/*/copyright
path-exclude=/usr/share/man/*
path-exclude=/usr/share/info/*
path-exclude=/usr/share/locale/*
path-include=/usr/share/locale/locale.alias
EOF

echo "[deb] packages"
CH="sudo chroot $MNT env DEBIAN_FRONTEND=noninteractive LANG=C.UTF-8 PATH=/usr/sbin:/usr/bin:/sbin:/bin"
$CH apt-get update
$CH apt-get install -y $PKGS
KV=$(ls "$MNT/usr/lib/modules" | sort -V | tail -1)
echo "[deb] kernel $KV"

echo "[deb] kurono overlay"
B=$WORK/bin; mkdir -p "$B"
musl-gcc -static -O2 -Wall -o "$B/kwl-proxy" "$HERE/src/kwl-proxy.c"
musl-gcc -static -O2 -Wall -o "$B/kwl-audio" "$HERE/src/kwl-audio.c"
sudo install -m755 "$B/kwl-proxy" "$B/kwl-audio" "$MNT/usr/bin/"
( cd "$HERE/overlay" && find . -type f ) | while read -r f; do
    m=644; [ -x "$HERE/overlay/$f" ] && m=755
    case "$f" in ./usr/sbin/*|./usr/bin/*|./usr/local/bin/*) m=755 ;; esac
    sudo install -D -m$m "$HERE/overlay/$f" "$MNT/${f#./}"
done
# /sbin is /usr/sbin on trixie (merged usr): the hypervisor's initramfs runs /sbin/kurono-init
[ -x "$MNT/sbin/kurono-init" ] || { echo "build_debian_guest: /sbin/kurono-init missing" >&2; exit 1; }
# the kernel comes from the host (DEBKERN.BIN): drop debian's own initrd and keep
# the root account password-less for the console autologin
sudo rm -f "$MNT"/boot/initrd.img-*
$CH passwd -d root >/dev/null
$CH apt-get clean
sudo rm -rf "$MNT"/var/lib/apt/lists/* "$MNT/usr/sbin/policy-rc.d"
sudo sh -c "printf 'nameserver 10.0.3.1\n' > '$MNT/etc/resolv.conf'"
sudo rm -f "$MNT/etc/machine-id"     # kurono-init makes one per image

echo "[deb] DEBKERN.BIN + DEBINIT.BIN"
sudo cp "$MNT/boot/vmlinuz-$KV" "$OUT/DEBKERN.BIN"
sudo chown "$(id -u):$(id -g)" "$OUT/DEBKERN.BIN"
T=$WORK/ird; sudo rm -rf "$T"; mkdir -p "$T/bin" "$T/mods" "$T/proc" "$T/sys" "$T/dev" "$T/newroot"
cp "$MNT/usr/bin/busybox" "$T/bin/busybox"
# the initramfs modules in dependency order, from modules.dep
python3 -I - "$MNT/usr/lib/modules/$KV" "$T/mods" <<'PY'
import sys, os, lzma
M, T = sys.argv[1], sys.argv[2]
dep = {}
for l in open(M + "/modules.dep"):
    k, _, v = l.strip().partition(":")
    dep[k] = v.split()
name = lambda p: os.path.basename(p).split(".ko")[0].replace("-", "_")
by = {name(k): k for k in dep}
want = ["virtio_pci", "virtio_blk", "virtio_console", "virtio_net", "ext4", "crc32c_intel", "crc32c_generic"]
order = []
def add(p):
    for d in dep[p]: add(d)
    if p not in order: order.append(p)
for w in want:
    if w in by: add(by[w])
with open(T + "/order.txt", "w") as f:
    for p in order:
        raw = open(M + "/" + p, "rb").read()
        if p.endswith(".xz"): raw = lzma.decompress(raw)
        n = name(p) + ".ko"
        open(T + "/" + n, "wb").write(raw)
        f.write(n + "\n")
print(len(order), "initramfs modules:", " ".join(name(p) for p in order))
PY
install -m755 "$HERE/initramfs_init.sh" "$T/init"
( cd "$T" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -9 ) > "$OUT/DEBINIT.BIN"
rm -rf "$T"

echo "[deb] finishing the image"
du -sh --exclude=proc --exclude=sys --exclude=dev "$MNT" 2>/dev/null | sed 's/^/[deb] used /' || true
umount_all
trap - EXIT INT TERM
e2fsck -fy "$IMG" >/dev/null 2>&1 || true
e2fsck -fn "$IMG" | tail -1
mv -f "$IMG" "$OUT/DEBIAN.IMG"
( cd "$OUT" && sha256sum DEBKERN.BIN DEBINIT.BIN DEBIAN.IMG > sha256.txt && echo "kernel $KV" >> sha256.txt )
ls -la "$OUT/DEBKERN.BIN" "$OUT/DEBINIT.BIN" "$OUT/DEBIAN.IMG"
echo "[deb] done: kernel $KV"
# end
