#!/bin/sh
# build-debian.sh: runs inside the builder root and makes what
# tools/debian_guest/build_debian_guest.sh makes on the developer host: an ext4
# debian root on /dev/vda (DEBIAN.IMG, label KURONO_DEBIAN) built by debootstrap
# from inside the builder (alpine's debootstrap, the Release signature checked
# with debian-archive-keyring), plus DEBKERN.BIN (the image's kernel) and
# DEBINIT.BIN (busybox initramfs with that kernel's virtio + ext4 modules).
set -e
. /kurono/kit/lib.sh
KIT=/kurono/kit
REL=${J_debian_release:-trixie}
MIRROR=${J_debian_mirror:-http://deb.debian.org/debian}
SECURITY=${J_debian_security:-http://security.debian.org/debian-security}
MNT=/target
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
      fonts-noto-core fonts-noto-color-emoji fonts-wqy-zenhei"
mkdir -p $MNT /out

kb_step 3 "format disk"
run "mkfs.ext4" mkfs.ext4 -q -F -L KURONO_DEBIAN /dev/vda
run "mount root" mount -t ext4 /dev/vda $MNT

umount_all() {
    # a mount can be stacked (debootstrap's own proc under ours): peel them all
    for m in dev/pts dev proc sys; do
        while umount "$MNT/$m" 2>/dev/null; do :; done
    done
}

kb_step 4 "debian base system"
# a failed try leaves a half made tree: start from the empty filesystem again
dbs() {
    find $MNT -mindepth 1 -maxdepth 1 ! -name lost+found -exec rm -rf {} +
    debootstrap --arch=amd64 --variant=minbase \
        --keyring=/usr/share/keyrings/debian-archive-keyring.gpg \
        --include=$BASE "$REL" $MNT "$MIRROR" || {
        [ -f $MNT/debootstrap/debootstrap.log ] && tail -n 15 $MNT/debootstrap/debootstrap.log >> $KB_LOG
        return 1
    }
}
# download estimate: the package names debootstrap would fetch (--print-debs),
# sized from the mirror's Packages index; a guess is better than silence, so
# any failure here is not fatal
dbs_need() {
    mkdir -p /tmp/pd
    debootstrap --arch=amd64 --variant=minbase --keyring=/usr/share/keyrings/debian-archive-keyring.gpg \
        --include=$BASE --print-debs "$REL" /tmp/pd "$MIRROR" 2>>$KB_LOG | tr -s ' \n' '\n\n' > /tmp/pd.names || return 1
    wget -q -O /tmp/Packages.xz "$MIRROR/dists/$REL/main/binary-amd64/Packages.xz" 2>>$KB_LOG || return 1
    unxz -c /tmp/Packages.xz | awk 'NR == FNR { w[$1] = 1; next }
        /^Package: / { p = $2 } /^Size: / { if (p in w) s += $2 } END { print s + 0 }' /tmp/pd.names - > /tmp/dbs.need
    rm -f /tmp/Packages.xz
}
dbs_need || echo 0 > /tmp/dbs.need
DBSN=$(cat /tmp/dbs.need)
[ "$DBSN" -gt 0 ] && { kb_need "$DBSN"; kb_watch "$DBSN" $MNT/var/cache/apt/archives '*.deb'; }
retry "debootstrap" dbs
kb_unwatch
kb_need 0
# the Release signature check is on (--keyring): insist that it said so
grep -q "Valid Release signature" $KB_LOG || die "debootstrap gave no valid Release signature"
kb_info "$(grep 'Valid Release signature' $KB_LOG | tail -n 1 | cut -c1-110)"

mount -t proc proc "$MNT/proc"
mount -t sysfs sys "$MNT/sys"
mount --bind /dev "$MNT/dev"
mkdir -p "$MNT/dev/pts"
mount --bind /dev/pts "$MNT/dev/pts" 2>/dev/null || mount -t devpts devpts "$MNT/dev/pts"
# no daemons start inside the chroot
printf '#!/bin/sh\nexit 101\n' > "$MNT/usr/sbin/policy-rc.d"
chmod 755 "$MNT/usr/sbin/policy-rc.d"
cp /etc/resolv.conf "$MNT/etc/resolv.conf"
# contrib + non-free: nvidia-driver / firmware come from there
cat > "$MNT/etc/apt/sources.list" <<EOR
deb $MIRROR $REL main contrib non-free non-free-firmware
deb $MIRROR $REL-updates main contrib non-free non-free-firmware
deb $SECURITY $REL-security main contrib non-free non-free-firmware
EOR
cat > "$MNT/etc/apt/apt.conf.d/90kurono" <<'EOR'
APT::Install-Recommends "false";
APT::Install-Suggests "false";
EOR

# no manuals, translations or changelogs in the image (150 MB); licences stay
cat > "$MNT/etc/dpkg/dpkg.cfg.d/90kurono-slim" <<'EOR'
path-exclude=/usr/share/doc/*
path-include=/usr/share/doc/*/copyright
path-exclude=/usr/share/man/*
path-exclude=/usr/share/info/*
path-exclude=/usr/share/locale/*
path-include=/usr/share/locale/locale.alias
EOR

kb_step 5 "debian packages"
CH="chroot $MNT env DEBIAN_FRONTEND=noninteractive LANG=C.UTF-8 PATH=/usr/sbin:/usr/bin:/sbin:/bin"
APT="-o Acquire::Retries=5 -o Dpkg::Use-Pty=0"
# debootstrap's cached debs are installed already: clear them so the download
# counter below starts at zero
$CH apt-get clean
retry "apt update" $CH apt-get $APT update
# the download size, exactly: --print-uris lists 'uri' name size hash
$CH apt-get $APT -y --print-uris install $PKGS 2>>$KB_LOG | awk '/^\x27/ { s += $3 } END { print s + 0 }' > /tmp/apt.need
kb_need "$(cat /tmp/apt.need)"
kb_watch "$(cat /tmp/apt.need)" $MNT/var/cache/apt/archives '*.deb'
retry "apt install" $CH apt-get $APT install -y $PKGS
kb_unwatch
kb_need 0
KV=$(ls "$MNT/usr/lib/modules" | sort -V | tail -n 1)
[ -n "$KV" ] || die "no kernel installed"
kb_info "kernel $KV"

kb_step 6 "kurono overlay"
install -m755 $KIT/bin/kwl-proxy $KIT/bin/kwl-audio "$MNT/usr/bin/"
( cd $KIT/overlay-debian && find . -type f ) | while read -r f; do
    m=644
    case "$f" in ./usr/sbin/*|./usr/bin/*|./usr/local/bin/*) m=755 ;; esac
    install -D -m$m "$KIT/overlay-debian/$f" "$MNT/${f#./}"
done
# /sbin is /usr/sbin on trixie (merged usr): the hypervisor's initramfs runs /sbin/kurono-init
[ -x "$MNT/sbin/kurono-init" ] || die "/sbin/kurono-init missing"
# the kernel comes from the host (DEBKERN.BIN): drop debian's own initrd and keep
# the root account password-less for the console autologin
rm -f "$MNT"/boot/initrd.img-*
run "passwd -d" $CH passwd -d root
run "apt clean" $CH apt-get clean
rm -rf "$MNT"/var/lib/apt/lists/* "$MNT/usr/sbin/policy-rc.d"
printf 'nameserver 10.0.3.1\n' > "$MNT/etc/resolv.conf"
rm -f "$MNT/etc/machine-id"     # kurono-init makes one per image

kb_step 7 "kernel and initramfs"
cp "$MNT/boot/vmlinuz-$KV" /out/DEBKERN.BIN
IRD=/build/ird
rm -rf $IRD; mkdir -p $IRD/bin $IRD/mods $IRD/proc $IRD/sys $IRD/dev $IRD/newroot
cp "$MNT/usr/bin/busybox" $IRD/bin/busybox
# the initramfs modules in dependency order, from modules.dep
mkmods "$MNT/usr/lib/modules/$KV" $IRD/mods ?virtio_pci ?virtio_blk ?virtio_console ?virtio_net ?ext4 ?crc32c_intel ?crc32c_generic || die "module resolver failed"
install -m755 $KIT/debian-init.sh $IRD/init
cpio_gz $IRD /out/DEBINIT.BIN
[ -s /out/DEBINIT.BIN ] || die "DEBINIT.BIN is empty"

kb_step 8 "check and export"
du -sk --exclude=proc --exclude=sys --exclude=dev "$MNT" 2>/dev/null | awk '{print "used " $1 " KiB"}' >> $KB_LOG || true
sync
umount_all
umount "$MNT" >> $KB_LOG 2>&1 || {
    grep " $MNT" /proc/mounts >> $KB_LOG
    for p in /proc/[0-9]*; do
        r=$(readlink $p/root 2>/dev/null); c=$(readlink $p/cwd 2>/dev/null)
        case "$r$c" in *$MNT*) echo "holder ${p#/proc/}: $(cat $p/comm) root=$r cwd=$c" >> $KB_LOG ;; esac
    done
    die "umount root failed"
}
e2fsck -fn /dev/vda > /tmp/e2fsck.out 2>&1 || { kb_info "$(tail -n 1 /tmp/e2fsck.out)"; die "e2fsck found problems"; }
kb_info "$(tail -n 1 /tmp/e2fsck.out)"
export_all debian "$KV" DEBKERN.BIN DEBINIT.BIN
# end
