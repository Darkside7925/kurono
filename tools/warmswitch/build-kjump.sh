#!/bin/sh
# reproducible build of the warm switch linux pieces, all under
# /mnt/sda4/kw/warmswitch:
#   linux 7.1.6 + CONFIG_KEXEC_JUMP=y ("7.1.6-kjump"), from the host config
#   kexec-tools 2.0.32, static, with the mb2 jump-back patch
# nothing is installed on the host. usage: build-kjump.sh [kernel|kexec|all]
set -eu

ws=${WS:-/mnt/sda4/kw/warmswitch}
here=$(cd "$(dirname "$0")" && pwd)
jobs=${JOBS:-8}
what=${1:-all}

# pinned inputs (sha256 also checked against the signed sha256sums.asc)
linux_ver=7.1.6
linux_sha=995dd7188d924662b94b48fd6fb783587267590e5b8bb33dade2c771e7d855c1
linux_url=https://cdn.kernel.org/pub/linux/kernel/v7.x
kx_ver=2.0.32
kx_sha=8f81422a5fd2362cf6cb001b511e535565ed0f32c2f4451fb5eb68fed6710a5d
kx_url=https://cdn.kernel.org/pub/linux/utils/kernel/kexec
# signing keys: greg kroah-hartman (linux stable), simon horman (kexec-tools)
gkh_fpr=647F28654894E3BD457199BE38DBBDC86092693E
horms_fpr=E27CD9A1F5ACC2FF4BFE7285D7CF64696A374FBE

export GNUPGHOME="$ws/gnupg"
mkdir -p "$ws/dl" "$ws/linux" "$ws/kexec-tools" "$GNUPGHOME"
chmod 700 "$GNUPGHOME"

fetch() {
	[ -f "$ws/dl/$2" ] || curl -sSf -o "$ws/dl/$2" "$1/$2"
}

# gpg --verify against an exact fingerprint, not just "some good sig"
verify_sig() {
	sig=$1
	data=$2
	fpr=$3
	gpg --batch --status-fd 1 --verify "$sig" "$data" 2> /dev/null |
		grep -q "^\[GNUPG:\] VALIDSIG $fpr " || {
		echo "signature check failed: $sig (want $fpr)" >&2
		exit 1
	}
}

check_sha() {
	echo "$2  $ws/dl/$1" | sha256sum -c --quiet - || exit 1
}

get_linux() {
	fetch "$linux_url" "linux-$linux_ver.tar.xz"
	fetch "$linux_url" "linux-$linux_ver.tar.sign"
	check_sha "linux-$linux_ver.tar.xz" "$linux_sha"
	gpg --batch --list-keys "$gkh_fpr" > /dev/null 2>&1 ||
		gpg --batch --auto-key-locate clear,wkd --locate-keys gregkh@kernel.org
	xz -dc "$ws/dl/linux-$linux_ver.tar.xz" > "$ws/dl/linux-$linux_ver.tar"
	verify_sig "$ws/dl/linux-$linux_ver.tar.sign" "$ws/dl/linux-$linux_ver.tar" "$gkh_fpr"
	rm -f "$ws/dl/linux-$linux_ver.tar"
	[ -d "$ws/linux/linux-$linux_ver" ] || tar -C "$ws/linux" -xf "$ws/dl/linux-$linux_ver.tar.xz"
}

build_kernel() {
	get_linux
	src=$ws/linux/linux-$linux_ver
	# owner patches (e.g. the aw88399 hda side codec the host kernel has)
	# go in $ws/linux/patches/*.patch and are applied once
	if [ -d "$ws/linux/patches" ]; then
		for p in "$ws/linux/patches"/*.patch; do
			[ -f "$p" ] || continue
			stamp="$src/.applied-$(basename "$p")"
			[ -f "$stamp" ] && continue
			patch -d "$src" -p1 < "$p"
			touch "$stamp"
		done
	fi
	if [ ! -f "$src/.config" ]; then
		cp /boot/config-$linux_ver "$src/.config"
		# intended differences from the host config: kexec jump, and a
		# localversion so the modules land in their own dir
		"$src/scripts/config" --file "$src/.config" \
			--set-str LOCALVERSION "-kjump" \
			--enable KEXEC_JUMP
		if [ "${KJUMP_DWARF:-0}" = 1 ]; then
			# host-identical dwarf + btf, zstd compressed: the tree peaks
			# near 25 GB
			"$src/scripts/config" --file "$src/.config" \
				--disable DEBUG_INFO_COMPRESSED_NONE \
				--enable DEBUG_INFO_COMPRESSED_ZSTD
		else
			# default: no dwarf (so no btf). sda6 is shared
			# and the dwarf build ran it out of space; the tree stays
			# under 8 GB
			"$src/scripts/config" --file "$src/.config" \
				--disable DEBUG_INFO_DWARF_TOOLCHAIN_DEFAULT \
				--enable DEBUG_INFO_NONE
		fi
		make -C "$src" olddefconfig
	fi
	grep -q '^CONFIG_KEXEC_JUMP=y' "$src/.config" || {
		echo "KEXEC_JUMP did not stick" >&2
		exit 1
	}
	nice -n 10 make -C "$src" -j"$jobs" bzImage modules
	# staged module tree for packaging; INSTALL_MOD_STRIP drops the debug
	# info from the .ko files like distro packages do
	rm -rf "$ws/linux/stage"
	make -C "$src" INSTALL_MOD_PATH="$ws/linux/stage" INSTALL_MOD_STRIP=1 modules_install
	cp "$src/arch/x86/boot/bzImage" "$ws/linux/vmlinuz-$linux_ver-kjump"
	cp "$src/.config" "$ws/linux/config-$linux_ver-kjump"
	cp "$src/System.map" "$ws/linux/System.map-$linux_ver-kjump"
}

build_kexec() {
	fetch "$kx_url" "kexec-tools-$kx_ver.tar.xz"
	fetch "$kx_url" "kexec-tools-$kx_ver.tar.sign"
	check_sha "kexec-tools-$kx_ver.tar.xz" "$kx_sha"
	gpg --batch --list-keys "$horms_fpr" > /dev/null 2>&1 || {
		curl -sSf -o "$ws/dl/horms.asc" \
			https://git.kernel.org/pub/scm/docs/kernel/pgpkeys.git/plain/keys/D7CF64696A374FBE.asc
		gpg --batch --import "$ws/dl/horms.asc"
	}
	xz -dc "$ws/dl/kexec-tools-$kx_ver.tar.xz" > "$ws/dl/kexec-tools-$kx_ver.tar"
	verify_sig "$ws/dl/kexec-tools-$kx_ver.tar.sign" "$ws/dl/kexec-tools-$kx_ver.tar" "$horms_fpr"
	rm -f "$ws/dl/kexec-tools-$kx_ver.tar"
	src=$ws/kexec-tools/kexec-tools-$kx_ver
	if [ ! -d "$src" ]; then
		tar -C "$ws/kexec-tools" -xf "$ws/dl/kexec-tools-$kx_ver.tar.xz"
		patch -d "$src" -p1 < "$here/kexec-tools-mb2-jumpback.patch"
	fi
	(cd "$src" && ./configure --prefix="$ws/kexec-tools/install" \
		--without-lzma --without-zstd LDFLAGS=-static && make -j4 && make install)
}

case $what in
kernel) build_kernel ;;
kexec) build_kexec ;;
all) build_kexec; build_kernel ;;
*) echo "usage: build-kjump.sh [kernel|kexec|all]" >&2; exit 2 ;;
esac
# end
