# Third-party notices

Kurono's own code is licensed under the GPL v2 (see `LICENSE`). The repository also ships some
third-party code, programs and data. Each one keeps its own license, listed below, and the full
license texts are in `licenses/`.

The bundled programs are separate executables. Kurono loads and runs them as their own processes,
so they are aggregated with Kurono, not linked into it.

If a source link below goes stale or doesn't match the binary in this repository, open an issue
and I'll provide the exact source for that component.

## Linked into the kernel

| Component | Where | License | Source |
| --- | --- | --- | --- |
| BearSSL | `src/third_party/bearssl/` | MIT, `licenses/MIT-BearSSL.txt` | https://bearssl.org/ |
| stb_image, stb_truetype | `src/third_party/stb_*.h` | public domain or MIT, at the end of each file | https://github.com/nothings/stb |
| lwext4 (jbd2 journal replay) | `src/third_party/lwext4/` | BSD-3-Clause, `licenses/BSD-3-Clause-lwext4.txt`; `src/ext4_extent.c` and `src/ext4_xattr.c` GPL-2.0-or-later, `LICENSE`; `include/misc/tree.h` BSD-2-Clause | https://github.com/antimatter-studios/lwext4 at 00edab4ee1c1bcdad2983471692adb6bc38929d5 (v1.1.3; upstream lineage of gkostka/lwext4) (`src/third_party/lwext4/UPSTREAM_COMMIT`) |

## Bundled programs and libraries

| Component | Where | License | Source |
| --- | --- | --- | --- |
| GNU Bash 5.2.37 (static, musl) | `src/userprogs/bash.elf` | GPL v3, `licenses/GPL-3.0.txt` | https://ftp.gnu.org/gnu/bash/bash-5.2.tar.gz plus https://ftp.gnu.org/gnu/bash/bash-5.2-patches/ (patches 001 to 037) |
| Git 2.47.3 (static, musl) | `src/userprogs/git.elf` | GPL v2, `LICENSE` | https://mirrors.edge.kernel.org/pub/software/scm/git/git-2.47.3.tar.xz |
| Git 2.47.3 `git-remote-http` (static, musl; linked with libcurl, mbedTLS and zlib below) | `src/userprogs/githttp.elf` | GPL v2, `LICENSE` | https://mirrors.edge.kernel.org/pub/software/scm/git/git-2.47.3.tar.xz, built by `tools/devkit/build_git_https.sh` |
| curl 8.11.1 and libcurl (static, musl) | `src/userprogs/curl.elf`, inside `githttp.elf` | curl license (MIT style), `licenses/curl.txt` | https://curl.se/download/curl-8.11.1.tar.xz |
| Mbed TLS 3.6.2 | inside `curl.elf` and `githttp.elf` | Apache 2.0 or GPL v2 or later (dual; used under GPL v2 or later with git), `licenses/Apache-2.0-or-GPL-2.0-mbedTLS.txt` | https://github.com/Mbed-TLS/mbedtls/releases/tag/mbedtls-3.6.2 |
| zlib 1.3.1 | inside `curl.elf` and `githttp.elf` | zlib license, `licenses/Zlib.txt` | https://github.com/madler/zlib/releases/tag/v1.3.1 |
| FFmpeg 5.1.11 (libavcodec 59.37.100), LGPL build | `src/userprogs/ffmpeg.elf` | LGPL v2.1 or later, `licenses/LGPL-2.1.txt` | https://ffmpeg.org/releases/ffmpeg-5.1.11.tar.xz, built by `tools/ffmpeg/build.sh` |
| dav1d 1.5.5 | inside `ffmpeg.elf` | BSD 2-Clause, `licenses/BSD-2-Clause-dav1d.txt` | https://download.videolan.org/pub/videolan/dav1d/1.5.5/dav1d-1.5.5.tar.xz |
| musl libc 1.2.6 | `src/userprogs/musl_libc.so` | MIT, `licenses/MIT-musl.txt` | https://musl.libc.org/ |
| gdk-pixbuf 2.42.12 | `src/assets/gdk-pixbuf/libgdk_pixbuf-2.0.so.0` | LGPL v2.1 or later, `licenses/LGPL-2.1.txt` | https://download.gnome.org/sources/gdk-pixbuf/2.42/gdk-pixbuf-2.42.12.tar.xz |
| SQLite (`lib/libsqlite3.so.0`) | `src/assets_nsslibs.tar` | public domain | https://sqlite.org/ |
| Alpine Linux guest: Linux 6.18.20-0-virt and 6.18.60-0-virt kernels, initramfs | `Alpine/` | Linux: GPL v2 (`LICENSE`). Initramfs packages: their own licenses (mostly GPL v2 and MIT) | Linux: https://kernel.org/. Alpine packages: https://gitlab.alpinelinux.org/alpine/aports |

## Fonts and emoji data packs (`EMOJI.PAK`, `FALLBK.PAK`, `NOTOEMJI.TTF`)

Not in the repository: `tools/emoji/mk_fontpack.py` builds them from the Debian 13 packages
installed on the build machine. They are root files on the KURONO partition, not linked into the
daily kernel. `src/ui/emoji_ranges.h` is generated from the Unicode data.

| Component | License | Source |
| --- | --- | --- |
| Noto Color Emoji 2.051 (pictures in `EMOJI.PAK`; `NOTOEMJI.TTF` unchanged) | SIL OFL 1.1, `licenses/OFL-1.1-Inter.txt` (same licence text) | https://github.com/googlefonts/noto-emoji, Debian `fonts-noto-color-emoji` 2.051-0+deb13u1 |
| Noto Sans, Noto Sans Symbols, Symbols 2, Math and script fonts 20201225 (`FALLBK.PAK`) | SIL OFL 1.1 | https://github.com/notofonts, Debian `fonts-noto-core` 20201225-2 |
| DejaVu Sans 2.37 (`FALLBK.PAK`) | Bitstream Vera / DejaVu licence (free) | https://dejavu-fonts.github.io/, Debian `fonts-dejavu-core` 2.37-8 |
| NanumGothic 3.x, for Hangul (`FALLBK.PAK`) | SIL OFL 1.1 | https://hangeul.naver.com/, Debian `fonts-nanum` 20200506-1 |
| Droid Sans Fallback (`FALLBK.PAK`) | Apache 2.0 | Debian `fonts-droid-fallback` 8.1.0r7 |
| CLDR 46 English emoji keywords (picker search, in `EMOJI.PAK`) | Unicode License v3 | https://cldr.unicode.org/, Debian `unicode-cldr-core` 46-0.1 |
| Unicode emoji data and names 15.1 | Unicode License v3 | https://www.unicode.org/Public/emoji/, Debian `unicode-data` 15.1.0-1 |

## Devkit pack (`DEVKIT.TAR`)

Not in the repository: `tools/devkit/` builds it from the sources below (`build_toolchain.sh`,
`build_tools.sh`, `mkdevkit.sh`), and Kurono unpacks it into `/system/devkit` on request. Every
program is a separate static executable.

| Component | License | Source |
| --- | --- | --- |
| GCC 14.3.0 (gcc, g++, cpp, cc1, cc1plus, libgcc, libstdc++) | GPL v3, `licenses/GPL-3.0.txt`; runtime libraries under the GCC Runtime Library Exception 3.1, `licenses/GCC-RUNTIME-EXCEPTION-3.1.txt` | https://ftp.gnu.org/gnu/gcc/gcc-14.3.0/ |
| GMP 6.3.0, MPFR 4.2.2, MPC 1.3.1 (linked into cc1/cc1plus) | LGPL v3, `licenses/LGPL-3.0.txt` | https://gmplib.org/, https://www.mpfr.org/, https://www.multiprecision.org/mpc/ |
| CPython 3.13.18 (static musl build of python-build-standalone 20261215, in DEVKIT.TAR) | PSF License 2.0 | https://github.com/astral-sh/python-build-standalone |
| Universal Ctags 6.2.0 (2b9b312, in DEVKIT.TAR) | GPL v2, `licenses/GPL-2.0-Linux-COPYING.txt` | https://github.com/universal-ctags/ctags |
| GNU Binutils 2.44 (as, ld, ar, nm, objdump, objcopy, readelf, strings, strip, addr2line, ...) | GPL v3, `licenses/GPL-3.0.txt` | https://ftp.gnu.org/gnu/binutils/binutils-2.44.tar.xz |
| musl libc 1.2.6 (libc.a, crt files, headers) | MIT, `licenses/MIT-musl.txt` | https://musl.libc.org/ |
| Linux 6.15.7 UAPI headers | GPL v2 with the Linux syscall note, `licenses/GPL-2.0-Linux-COPYING.txt`, `licenses/Linux-syscall-note.txt` | https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-6.15.7.tar.xz |
| musl-cross-make (build recipe only) | MIT | https://github.com/richfelker/musl-cross-make |
| GNU Make 4.4.1 | GPL v3, `licenses/GPL-3.0.txt` | https://ftp.gnu.org/gnu/make/make-4.4.1.tar.gz |
| NASM 2.16.03 | BSD 2-clause, `licenses/BSD-2-Clause-NASM.txt` | https://www.nasm.us/pub/nasm/releasebuilds/2.16.03/ |
| strace 6.12 | LGPL v2.1 or later, `licenses/LGPL-2.1-or-later-strace.txt` | https://github.com/strace/strace/releases/tag/v6.12 |
| file 5.46 (and its magic database) | BSD 2-clause, `licenses/BSD-2-Clause-file.txt` | https://astron.com/pub/file/file-5.46.tar.gz |
| GNU nano 8.3 | GPL v3, `licenses/GPL-3.0.txt` | https://ftp.gnu.org/gnu/nano/nano-8.3.tar.xz |
| ncurses 6.5 (linked into nano) | MIT/X11 style, `licenses/MIT-ncurses.txt` | https://ftp.gnu.org/gnu/ncurses/ncurses-6.5.tar.gz |
| jq 1.7.1 (upstream static release binary) | MIT (with the bundled oniguruma and decNumber notices), `licenses/MIT-jq.txt` | https://github.com/jqlang/jq/releases/tag/jq-1.7.1 |
| ripgrep 14.1.1 (upstream static musl release binary) | MIT or Unlicense, `licenses/MIT-ripgrep.txt` | https://github.com/BurntSushi/ripgrep/releases/tag/14.1.1 |
| gnu-efi 4.0.2 (headers, `crt0-efi-x86_64.o`, `libgnuefi.a`, `libefi.a`, `elf_x86_64_efi.lds`; Alpine v3.23 `gnu-efi` and `gnu-efi-dev` packages, unmodified) | BSD 2-clause and BSD 3-clause (Hewlett-Packard, Intel and others), `licenses/BSD-gnu-efi.txt` | https://github.com/ncroxon/gnu-efi, https://dl-cdn.alpinelinux.org/alpine/v3.23/main/x86_64/ |

## Data and fonts

| Component | Where | License | Source |
| --- | --- | --- | --- |
| ICU data 78 | `src/assets/icu/icudt78l.dat` | Unicode License v3, `licenses/Unicode-ICU.txt` | https://github.com/unicode-org/icu |
| Mozilla CA root store (Debian ca-certificates 20250419) | `src/system/claude_cabundle.inc` | MPL 2.0, `licenses/MPL-2.0.txt` | https://salsa.debian.org/debian/ca-certificates |
| xkeyboard-config | `src/assets_xkb.tar`, `src/assets/keymaps/keymaps.bin` (built from it) | MIT/X11 style, `licenses/MIT-xkeyboard-config.txt` | https://gitlab.freedesktop.org/xkeyboard-config/xkeyboard-config |
| Inter | `src/assets/fonts/Inter-*.otf` | SIL Open Font License 1.1, `licenses/OFL-1.1-Inter.txt` | https://github.com/rsms/inter |
| Red Hat Display (Black, Bold, SemiBold, Medium; the lock screen) | `src/assets/fonts/RedHatDisplay-*.otf` | SIL Open Font License 1.1, `src/assets/fonts/OFL-RedHatDisplay.txt` | https://github.com/RedHatOfficial/RedHatFont |
| DejaVu Sans Mono | `src/assets/fonts/DejaVuSansMono.ttf` | DejaVu/Bitstream Vera license, `src/assets/fonts/LICENSE-DejaVu.txt` | https://dejavu-fonts.github.io/ |
| FFmpeg presets | `tools/ffmpeg-8.1-essentials_build/` | FFmpeg's license, `tools/ffmpeg-8.1-essentials_build/LICENSE` | https://www.gyan.dev/ffmpeg/builds/ |

## Not third-party

The icon set (`src/assets/icons/`), the logo and the two wallpapers ("Mist" and "Peaks",
rendered by `tools/wallpapers/gen.py`) are original and part of Kurono under the GPL v2.

The Linux drivers that KLD runs are not stored in this repository. `kld/tools/fetch_linux.sh`
downloads the Linux 6.12.99 source (GPL v2) from kernel.org, and the drivers are built from that.
