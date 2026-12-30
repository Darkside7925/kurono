#!/bin/bash
# build_lkl.sh [WORKDIR] - fetch and build LKL (the Linux Kernel Library,
# github.com/lkl/linux) as static musl programs for Kurono. LKL is the real
# Linux kernel built as a user-space library: its filesystem drivers (ntfs3,
# ext4, btrfs, xfs, exfat, f2fs, vfat, iso9660, udf) run inside one ordinary
# Linux program on Kurono's syscall layer (KLS). GPL-2.0, like the kernel: it
# stays a separate program (a pack file), never linked into Kurono.
#
# WORKDIR (default /mnt/sda4/kw/lkl) holds the source trees and the build; it is
# big (about 3 GB), keep it off /home and out of the repo. Output:
#   WORKDIR/out/cptofs    (cpfromfs is the same binary under that name)
#   WORKDIR/out/klkl      (Kurono's LKL file server, tools/lkl/klkl.c)
# needs: git, gcc, musl-gcc (musl-tools), bison, flex, bc, linux uapi headers
# in /usr/include.
set -euo pipefail
W=${1:-/mnt/sda4/kw/lkl}
HERE=$(cd "$(dirname "$0")" && pwd)
LKL_REPO=https://github.com/lkl/linux.git
LKL_REV=d0f76a77e8c2ca68bd7d96190b8da09040eab072      # 2026-09-28, linux 6.12 base
ARGP_REPO=https://github.com/argp-standalone/argp-standalone.git
ARGP_REV=8ded2bc942740b5d291e450af661c5090dc3ca38     # musl has no argp; cptofs needs it
J=${J:-$(nproc)}
mkdir -p "$W"
fetch() {   # dir repo rev
  if [ ! -d "$W/$1/.git" ]; then
    git init -q "$W/$1"; git -C "$W/$1" remote add origin "$2"
  fi
  if [ "$(git -C "$W/$1" rev-parse -q --verify HEAD 2>/dev/null)" != "$3" ]; then
    git -C "$W/$1" fetch -q --depth 1 origin "$3"
    git -C "$W/$1" checkout -q --force FETCH_HEAD
  fi
}
fetch src "$LKL_REPO" "$LKL_REV"
fetch argp "$ARGP_REPO" "$ARGP_REV"

# sysroot for the musl host side: argp + the kernel uapi headers musl lacks
S=$W/sysroot
mkdir -p "$S/include" "$S/lib" "$W/argp-build"
if [ ! -f "$S/lib/libargp.a" ]; then
  cat > "$W/argp-build/config.h" <<'H'
#define HAVE_CONFIG_H 1
#define HAVE_UNISTD_H 1
#define HAVE_ALLOCA_H 1
#define HAVE_EX_USAGE 1
#define HAVE_ASPRINTF 1
#define HAVE_STRCHRNUL 1
#define HAVE_STRNDUP 1
#define HAVE_MEMPCPY 1
#define HAVE_DECL_PROGRAM_INVOCATION_NAME 1
#define HAVE_DECL_PROGRAM_INVOCATION_SHORT_NAME 1
#define HAVE_DECL_FWRITE_UNLOCKED 1
#define HAVE_DECL_CLEARERR_UNLOCKED 1
#define HAVE_DECL_FEOF_UNLOCKED 1
#define HAVE_DECL_FERROR_UNLOCKED 1
#define HAVE_DECL_FFLUSH_UNLOCKED 1
#define HAVE_DECL_FGETS_UNLOCKED 1
#define HAVE_DECL_FPUTC_UNLOCKED 1
#define HAVE_DECL_FPUTS_UNLOCKED 1
#define HAVE_DECL_FLOCKFILE 1
#define HAVE_DECL_PUTC_UNLOCKED 1
#define HAVE_GCC_ATTRIBUTE 1
#define NORETURN __attribute__ ((__noreturn__))
#define PRINTF_STYLE(f, a) __attribute__ ((__format__ (__printf__, f, a)))
#define UNUSED __attribute__ ((__unused__))
H
  for f in argp-ba argp-eexst argp-fmtstream argp-help argp-parse argp-pv argp-pvh; do
    musl-gcc -D_GNU_SOURCE -DHAVE_CONFIG_H -O2 -I"$W/argp-build" -I"$W/argp" -c "$W/argp/$f.c" -o "$W/argp-build/$f.o"
  done
  ar rcs "$S/lib/libargp.a" "$W"/argp-build/*.o
  cp "$W/argp/argp.h" "$S/include/"
fi
if [ ! -f "$S/include/asm/types.h" ]; then
  # debian's uapi headers are symlinks: copy the files themselves
  cp -rL /usr/include/linux /usr/include/asm-generic "$S/include/"
  if [ -d /usr/include/x86_64-linux-gnu/asm ]; then cp -rL /usr/include/x86_64-linux-gnu/asm "$S/include/asm"
  else cp -rL /usr/include/asm "$S/include/asm"; fi
fi

# compiler wrapper: the kernel half (-nostdinc) passes through; the host half
# gets the sysroot, sys/types.h + limits.h (glibc pulls them in implicitly) and
# static non-pie links with argp.
CC=$W/kmusl-cc
cat > "$CC" <<H
#!/bin/bash
S=$S
H
cat >> "$CC" <<'H'
case " $* " in *" -nostdinc "*) exec musl-gcc "$@";; esac
link=1; args=()
for a in "$@"; do
  case "$a" in -c|-E|-S|-M|-MM) link=0;; esac
  case "$a" in -pie) continue;; esac
  args+=("$a")
done
if [ $link = 1 ] && [[ " $* " != *" -shared "* ]] && [[ " $* " != *" -r "* ]]; then
  exec musl-gcc -isystem $S/include -L$S/lib -static -no-pie "${args[@]}" -largp
fi
case " $* " in *" -E "*) exec musl-gcc -isystem $S/include "${args[@]}";; esac
exec musl-gcc -isystem $S/include -include sys/types.h -include limits.h "${args[@]}"
H
chmod +x "$CC"

# kernel config: LKL's defconfig plus every filesystem we want, utf8 names
cp "$W/src/arch/lkl/configs/defconfig" "$W/src/arch/lkl/configs/kurono_defconfig"
cat "$HERE/kurono_lkl.config" >> "$W/src/arch/lkl/configs/kurono_defconfig"

L=$W/src/tools/lkl
M="make -C $L CC=$CC KCONFIG=kurono_defconfig"
# first pass writes Makefile.conf + .config, the second builds (lkl's makefile
# needs the re-read); a changed config wipes the old .config
if ! cmp -s "$W/src/arch/lkl/configs/kurono_defconfig" "$W/kurono_defconfig.used" 2>/dev/null; then
  rm -f "$W/src/.config" "$L/Makefile.conf"
  cp "$W/src/arch/lkl/configs/kurono_defconfig" "$W/kurono_defconfig.used"
fi
$M -j"$J" "$L/cptofs" >/dev/null 2>&1 || true
$M -j"$J" "$L/cptofs"
mkdir -p "$W/out"
strip -o "$W/out/cptofs" "$L/cptofs"
# klkl: Kurono's LKL server (mount by partition, read-only by default)
if [ -f "$HERE/klkl.c" ]; then
  "$CC" -O2 -Wall -Wno-format-truncation -I"$L/include" -c -o "$W/out/klkl.o" "$HERE/klkl.c"
  "$CC" -o "$W/out/klkl" "$W/out/klkl.o" "$L/liblkl.a" -lpthread -lrt
  strip "$W/out/klkl"
fi
ls -la "$W/out"
