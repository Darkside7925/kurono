#!/bin/bash
# mkdevkit.sh - assemble DEVKIT.TAR (members devkit/...) for the KURONO partition.
#   in:  work/toolchain (musl-cross-make NATIVE=1: gcc/g++ 14.3, binutils 2.44, musl 1.2.6,
#        linux 6.15 headers), work/root/devkit (build_tools.sh: make nasm strace file nano jq rg ldd);
#        gnu-efi comes from the pinned apks in $D/src
#   out: DEVKIT.TAR here, and a copy at <repo>/devkit/DEVKIT.TAR if a repo path is given
#        (`make pack` puts it into build/pack/).
# kurono unpacks it into /system/devkit (`devkit install`); gcc is relocatable, so it
# finds its libexec/include/lib relative to /system/devkit/bin.
set -euo pipefail
D=${D:-$HOME/kw/devkit}; W=$D/work
TC=$W/toolchain; TR=$W/root/devkit
[ -x $TC/bin/x86_64-linux-musl-gcc ] || [ -x $TC/bin/gcc ] || { echo "no native toolchain in $TC" >&2; exit 1; }
ST=$(mktemp -d); trap 'rm -rf "$ST"' EXIT
K=$ST/devkit
cp -a $TC $K
cp -a $TR/. $K/
# gnu-efi 4.0.2 (Alpine v3.23 main, BSD-2-Clause): headers, crt0, libgnuefi.a, libefi.a and the
# linker script, so the native kernel build can make the .efi loaders. sha256 pinned.
GE=$D/src; GEB=https://dl-cdn.alpinelinux.org/alpine/v3.23/main/x86_64
for a in gnu-efi-4.0.2-r0.apk:1e26613da19b4cb5e8e44b420ce65ca35c6160b9433d8ba9471d4896ae427044 gnu-efi-dev-4.0.2-r0.apk:95e4b40aeb056fe6eccf543e6a652dee6c88a64b8a6ec6bdd9afef47f83f8995; do
  f=${a%%:*}; h=${a##*:}
  [ -f $GE/$f ] || curl -fsSL -o $GE/$f $GEB/$f
  echo "$h  $GE/$f" | sha256sum -c - >/dev/null || { echo "bad checksum for $f" >&2; exit 1; }
  mkdir -p $ST/ge && tar -xzf $GE/$f -C $ST/ge 2>/dev/null || true
done
mkdir -p $K/include $K/lib
cp -a $ST/ge/usr/include/efi $K/include/
cp -a $ST/ge/usr/lib/crt0-efi-x86_64.o $ST/ge/usr/lib/libgnuefi.a $ST/ge/usr/lib/libefi.a $ST/ge/usr/lib/elf_x86_64_efi.lds $K/lib/
rm -rf $ST/ge
cd $K/bin
# plain names for the target-prefixed tools (the native toolchain installs both on some versions)
for t in gcc g++ c++ cpp gcc-ar gcc-nm gcc-ranlib as ld ld.bfd ar nm ranlib strip objdump objcopy readelf addr2line size strings c++filt elfedit gprof; do
  [ -e $t ] || { [ -e x86_64-linux-musl-$t ] && ln -s x86_64-linux-musl-$t $t; } || true
done
[ -e cc ] || ln -s gcc cc
# the native toolchain's sysroot is its own root (gcc -print-sysroot = bin/..) and it looks
# for <sysroot>/usr/include and usr/lib: point usr at the tree itself
ln -sfn . $K/usr
# static by default (kurono runs static programs best; -shared still works): a driver
# self-spec adds -static, and libgcc_eh joins -lgcc because %{static} in the stock link
# specs does not see a self-spec flag
GV=$(ls $K/lib/gcc/x86_64-linux-musl)
printf '*self_spec:\n+ %%{!shared:%%{!static-pie:%%{!static:-static}}}\n\n*libgcc:\n%%{shared:-lgcc_s} -lgcc -lgcc_eh\n\n' > $K/lib/gcc/x86_64-linux-musl/$GV/specs
# every symlink gets an absolute target under /system/devkit (where kurono unpacks it):
# kvfs follows relative targets, but absolute ones keep the pack independent of that
find $K -type l | while read -r l; do
  t=$(readlink "$l"); case "$t" in /*) continue;; esac
  a=$(realpath -m -s "$(dirname "$l")/$t"); ln -sfn "/system/devkit${a#$K}" "$l"
done
# drop what a user never runs, keep everything gcc needs
rm -rf $K/share/man $K/share/info $K/share/doc
find $K -name '*.la' -delete
# strip host-side debug info from the executables (not from .a/.o: those are the target libs)
find $K/bin $K/libexec -type f -perm -u+x -exec sh -c 'file -b "$1" | grep -q ELF && strip "$1"' _ {} \; 2>/dev/null || true
cat > $K/README <<'TXT'
Kurono devkit: static musl gcc/g++ 14.3, binutils 2.44, musl 1.2.6 + linux 6.15 headers,
GNU make 4.4.1, nasm 2.16.03, strace 6.12, file 5.46, nano 8.3 (ncurses 6.5), jq 1.7.1,
ripgrep 14.1.1, an ldd script, and gnu-efi 4.0.2 (usr/include/efi, usr/lib/crt0-efi-x86_64.o,
libgnuefi.a, libefi.a, elf_x86_64_efi.lds) for building the EFI loaders. Licenses: see THIRD_PARTY_NOTICES.md in the Kurono tree.
Built by tools/devkit/ (build_toolchain.sh, build_tools.sh, mkdevkit.sh).
TXT
cd $ST
tar --format=gnu --owner=0 --group=0 -cf $D/DEVKIT.TAR devkit
ls -la $D/DEVKIT.TAR
echo "files: $(tar -tf $D/DEVKIT.TAR | wc -l), longest name: $(tar -tf $D/DEVKIT.TAR | awk '{print length}' | sort -n | tail -1)"
if [ $# -ge 1 ]; then mkdir -p "$1/devkit" && cp $D/DEVKIT.TAR "$1/devkit/DEVKIT.TAR" && echo "copied to $1/devkit/DEVKIT.TAR"; fi
