#!/bin/sh
# build-alpine.sh: runs inside the builder root and makes what
# tools/alpine_guest/scripts/build_rootfs.sh + build_initramfs.sh make on
# the developer host: an ext4 alpine root on /dev/vda (ALPINE.IMG) and the
# initramfs ALPINIT.BIN. the root starts from apk --initdb plus the minirootfs
# package set (instead of the minirootfs tarball); the kernel modules come from
# the verified linux-virt package (instead of modloop); the kernel itself is
# supplied by the host.
set -e
. /kurono/kit/lib.sh
KIT=/kurono/kit
KV=$J_kv
MIRROR=${J_alpine_mirror:-https://dl-cdn.alpinelinux.org/alpine}
BRANCH=${J_alpine_branch:-v3.23}
# alpine-minirootfs's package set, then what build_rootfs.sh adds
MINI="alpine-baselayout alpine-keys alpine-release apk-tools busybox busybox-binsh ca-certificates-bundle libcrypto3 libssl3 musl musl-utils scanelf ssl_client zlib"
PKGS="alpine-base e2fsprogs ncurses-terminfo-base pulseaudio pulseaudio-utils alsa-utils alsa-plugins-pulse
      e2fsprogs-extra bash bash-completion curl git sudo less nano file htop procps-ng util-linux-misc tar xz unzip
      openssh-client nodejs npm python3 gcompat libstdc++ dbus tzdata
      font-dejavu font-noto font-noto-emoji font-wqy-zenhei fontconfig shared-mime-info hicolor-icon-theme adwaita-icon-theme"
# e2fsprogs-extra: resize2fs, the disk grows on the first start. gcompat and libstdc++: programs built for
# other distros. fonts: a browser without any draws no text at all.
mkdir -p /build /out
mount -t tmpfs tmpfs /build
T=/build/root
C=/build/cache
mkdir -p $T/etc/apk $C

kb_step 3 "alpine base system"
cat > $T/etc/apk/repositories <<EOR
$MIRROR/$BRANCH/main
$MIRROR/$BRANCH/community
EOR
APK="apk --root $T --keys-dir /etc/apk/keys --repositories-file $T/etc/apk/repositories --cache-dir $C --no-progress"
retry "alpine database" $APK add --initdb
retry "alpine index" $APK update
apk_need $C $APK -- $MINI $PKGS
kb_watch "${APK_NEED:-0}" $C '*.apk'
retry "alpine packages" $APK add $MINI $PKGS
kb_unwatch
kb_need 0
rm -rf $C
# apk's device nodes in the image root: the guest mounts devtmpfs over /dev
rm -rf $T/dev/*

kb_step 4 "kernel modules and overlay"
# the kernel is supplied by the host (like wsl2): only its modules live in the
# image, from the verified linux-virt package; the copy of the kernel image that
# package keeps next to them is left out
mkdir -p $T/lib/modules
tar xzf /kurono/linux-virt.apk -C $T lib/modules/$KV >> $KB_LOG 2>&1 || die "unpacking the kernel modules failed"
[ -f $T/lib/modules/$KV/modules.dep ] || die "no modules for $KV in linux-virt"
rm -f $T/lib/modules/$KV/vmlinuz
cp -a $KIT/overlay-alpine/. $T/
install -m755 $KIT/bin/kwl-proxy $KIT/bin/kwl-audio $T/usr/bin/
# the overlay's modes come from the kernel's cpio: set them by path
( cd $KIT/overlay-alpine && find . -type f ) | while read -r f; do
    case $f in
        ./usr/bin/*|./usr/sbin/*|./usr/local/bin/*|./etc/init.d/*) chmod 755 "$T/$f" ;;
        *) chmod 644 "$T/$f" ;;
    esac
done
chmod 755 $T/usr/bin/kwl-proxy $T/usr/bin/kwl-audio
for s in devfs dmesg mdev hwdrivers; do ln -sf /etc/init.d/$s $T/etc/runlevels/sysinit/$s; done
for s in modules sysctl hostname bootmisc syslog networking fsck root localmount; do ln -sf /etc/init.d/$s $T/etc/runlevels/boot/$s; done
for s in kurono-agent kwl-proxy kurono-pulse kurono-audio local; do ln -sf /etc/init.d/$s $T/etc/runlevels/default/$s; done
for s in mount-ro killprocs savecache; do ln -sf /etc/init.d/$s $T/etc/runlevels/shutdown/$s; done
# no password login on the local console only; root stays locked for anything else
sed -i 's/^root:[^:]*:/root:*:/' $T/etc/shadow
echo "hvc0" > $T/etc/securetty

kb_step 5 "root filesystem"
du -sh $T | sed 's/^/rootfs /' >> $KB_LOG
run "mkfs.ext4" mkfs.ext4 -q -F -L alpine-root -O ^metadata_csum_seed -d $T /dev/vda

kb_step 6 "initramfs"
IRD=/build/ird
mkdir -p $IRD/bin $IRD/mods $IRD/proc $IRD/sys $IRD/dev $IRD/newroot /out
cp /kurono/busybox.static $IRD/bin/busybox
mkmods $T/lib/modules/$KV $IRD/mods virtio_blk ext4 || die "initramfs modules not found in $KV"
install -m755 $KIT/alpine-init.sh $IRD/init
cpio_gz $IRD /out/ALPINIT.BIN
[ -s /out/ALPINIT.BIN ] || die "ALPINIT.BIN is empty"

kb_step 7 "check and export"
sync
umount /build 2>/dev/null || true
e2fsck -fn /dev/vda > /tmp/e2fsck.out 2>&1 || { kb_info "$(tail -n 1 /tmp/e2fsck.out)"; die "e2fsck found problems"; }
kb_info "$(tail -n 1 /tmp/e2fsck.out)"
export_all alpine "$KV" ALPINIT.BIN
# end
