#!/bin/bash
# build_rootfs.sh [SIZE_MB]: official alpine minirootfs + alpine-base/openrc
# (installed with apk.static from dl-cdn) + the netboot kernel's modules + the
# kurono overlay -> ALPINE.IMG, an ext4 image for the guest's virtio disk.
# needs sudo (apk runs package scripts in a chroot, files must be root owned).
set -e
G=${G:-$HOME/kw/kw_alp/guest}
SZ=${1:-3072}
OUT=${OUT:-$G/out}; mkdir -p $OUT
R=/var/tmp/kalp_rootfs
# the wayland bridge proxy, static musl
musl-gcc -static -O2 -Wall -o $G/overlay/usr/bin/kwl-proxy $G/kwl/kwl-proxy.c
# the guest audio pipe forwarder, static musl
musl-gcc -static -O2 -Wall -o $G/overlay/usr/bin/kwl-audio $G/audio/kwl-audio.c
KV=$(ls $G/dl/modloop/modules | grep -v firmware | head -1)
sudo rm -rf $R; sudo mkdir -p $R
sudo tar -xzf $G/dl/alpine-minirootfs-*-x86_64.tar.gz -C $R
sudo $G/dl/apkstatic/sbin/apk.static --root $R --keys-dir $R/etc/apk/keys \
    --repositories-file $R/etc/apk/repositories --update-cache --no-progress \
    add alpine-base e2fsprogs ncurses-terminfo-base pulseaudio pulseaudio-utils alsa-utils alsa-plugins-pulse \
        e2fsprogs-extra bash bash-completion curl git sudo less nano file htop procps-ng util-linux-misc tar xz unzip \
        openssh-client nodejs npm python3 gcompat libstdc++ dbus tzdata \
        font-dejavu font-noto font-noto-emoji font-wqy-zenhei fontconfig shared-mime-info hicolor-icon-theme adwaita-icon-theme
# the kernel is supplied by the host (like wsl2): only its modules live here
sudo mkdir -p $R/lib/modules
sudo cp -a $G/dl/modloop/modules/$KV $R/lib/modules/
sudo cp -a $G/overlay/. $R/
sudo chown -R 0:0 $R/etc/inittab $R/etc/init.d/kurono-agent $R/usr/sbin/kurono-agent $R/usr/sbin/kurono-autologin \
    $R/etc/network $R/etc/hostname $R/etc/hosts $R/etc/fstab $R/etc/modules $R/etc/motd $R/etc/sysctl.d $R/etc/conf.d/hwclock $R/etc/init.d/kwl-proxy $R/usr/bin/kwl-proxy $R/etc/profile.d/kurono-wayland.sh \
    $R/etc/init.d/kurono-pulse $R/etc/init.d/kurono-audio $R/usr/bin/kwl-audio $R/etc/pulse $R/etc/asound.conf $R/etc/profile.d/kurono-audio.sh
for s in devfs dmesg mdev hwdrivers; do sudo ln -sf /etc/init.d/$s $R/etc/runlevels/sysinit/$s; done
for s in modules sysctl hostname bootmisc syslog networking fsck root localmount; do sudo ln -sf /etc/init.d/$s $R/etc/runlevels/boot/$s; done
for s in kurono-agent kwl-proxy kurono-pulse kurono-audio local; do sudo ln -sf /etc/init.d/$s $R/etc/runlevels/default/$s; done
for s in mount-ro killprocs savecache; do sudo ln -sf /etc/init.d/$s $R/etc/runlevels/shutdown/$s; done
# no password login on the local console only; root stays locked for anything else
sudo sed -i 's/^root:[^:]*:/root:*:/' $R/etc/shadow
echo "hvc0" | sudo tee $R/etc/securetty >/dev/null
sudo rm -f $OUT/ALPINE.IMG
sudo mkfs.ext4 -q -F -L alpine-root -O ^metadata_csum_seed -d $R $OUT/ALPINE.IMG ${SZ}M
sudo chown $(id -u):$(id -g) $OUT/ALPINE.IMG
sudo du -sh $R
e2fsck -fn $OUT/ALPINE.IMG | tail -1
ls -la $OUT/ALPINE.IMG
# end
