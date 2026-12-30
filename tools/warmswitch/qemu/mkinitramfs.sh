#!/bin/sh
# build the kswitch qemu test initramfs: static busybox, the patched static
# kexec, kswitch, kjstub.elf and (optionally) kurono_base.elf
#
# usage: mkinitramfs.sh OUT.cpio.gz [kurono_base.elf]
set -eu

here=$(cd "$(dirname "$0")" && pwd)
ws=/mnt/sda4/kw/warmswitch
out=$1
kurono=${2:-}

root=$(mktemp -d "$ws/qemu/initramfs.XXXXXX")
trap 'rm -rf "$root"' EXIT

mkdir -p "$root/bin" "$root/sbin" "$root/proc" "$root/sys" "$root/dev" "$root/run" "$root/etc"
cp /usr/bin/busybox "$root/bin/busybox"
# /init is a #!/bin/sh script, so sh must exist before --install runs
ln -s busybox "$root/bin/sh"
cp "$ws/kexec-tools/install/sbin/kexec" "$root/sbin/kexec"
cp "$here/../kswitch" "$root/sbin/kswitch"
cat > "$root/sbin/kswitch.conf" << 'EOF'
# kswitch settings for the qemu test
KEXEC=/sbin/kexec
KS_LOG=/run/kswitch.log
EOF
# KS_KURONO_CMDLINE at build time: extra kurono cmdline for every load, e.g.
# "kurono.ws.autoback=10" so kurono switches back by itself
if [ -n "${KS_KURONO_CMDLINE:-}" ]; then
	echo "KS_CMDLINE=\${KS_CMDLINE-$KS_KURONO_CMDLINE}" >> "$root/sbin/kswitch.conf"
fi
cp "$ws/qemu/kjstub.elf" "$root/kjstub.elf"
# the kernel has no IKCONFIG; kswitch reads /boot/config-$(uname -r) like on
# the host
mkdir -p "$root/boot"
krel=$(cat "$ws/linux/linux-7.1.6/include/config/kernel.release")
cp "$ws/linux/linux-7.1.6/.config" "$root/boot/config-$krel"
[ -n "$kurono" ] && cp "$kurono" "$root/kurono_base.elf"
cp "$here/init" "$root/init"
chmod +x "$root/init" "$root/sbin/kswitch"
# kswitch reads the image's load segments with readelf when present; busybox
# has none, so the qemu test uses the default 0x1000..0x7ffffff area
(cd "$root" && find . | cpio -o -H newc --quiet) | gzip -1 > "$out"
echo "initramfs: $out ($(du -h "$out" | cut -f1))"
# end
