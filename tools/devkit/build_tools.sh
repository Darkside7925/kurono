#!/bin/bash
# build_tools.sh - the devkit's small tools, static musl, prefix /system/devkit.
#   make nasm strace file(+magic) nano(+ncurses terminfo) ; jq and rg are upstream static releases.
set -e
D=${D:-$HOME/kw/devkit}; S=$D/src; W=$D/work/tools; R=$D/work/root/devkit
PFX=/system/devkit
mkdir -p $W $R/bin $S
cd $S
get() { [ -s "$2" ] || timeout 300 curl -sSLf -o "$2" "$1"; }
get https://ftpmirror.gnu.org/gnu/make/make-4.4.1.tar.gz make-4.4.1.tar.gz
get https://www.nasm.us/pub/nasm/releasebuilds/2.16.03/nasm-2.16.03.tar.xz nasm-2.16.03.tar.xz
get https://github.com/strace/strace/releases/download/v6.12/strace-6.12.tar.xz strace-6.12.tar.xz
get https://astron.com/pub/file/file-5.46.tar.gz file-5.46.tar.gz
get https://ftpmirror.gnu.org/gnu/ncurses/ncurses-6.5.tar.gz ncurses-6.5.tar.gz
get https://ftpmirror.gnu.org/gnu/nano/nano-8.3.tar.xz nano-8.3.tar.xz
get https://github.com/jqlang/jq/releases/download/jq-1.7.1/jq-linux-amd64 jq-linux-amd64
get https://github.com/BurntSushi/ripgrep/releases/download/14.1.1/ripgrep-14.1.1-x86_64-unknown-linux-musl.tar.gz ripgrep-14.1.1-x86_64-unknown-linux-musl.tar.gz
sha256sum *.tar.* jq-linux-amd64 > $D/tools.sha256
K=$D/work/prefix/kinc     # linux kernel headers for musl-gcc (from build_git_https.sh)
export CC="musl-gcc -static -I$K" CFLAGS="-O2" LDFLAGS="-static"
ex() { [ -d $W/$2 ] || { mkdir $W/$2.tmp; tar -C $W/$2.tmp -xf $S/$1 --strip-components=1; mv $W/$2.tmp $W/$2; }; }
cd $W
ex make-4.4.1.tar.gz make; (cd make && [ -x make ] || { ./configure --prefix=$PFX --disable-nls --without-guile && make -j8; }; cp make $R/bin/make)
ex nasm-2.16.03.tar.xz nasm; (cd nasm && [ -x nasm ] || { ./configure --prefix=$PFX && make -j8 nasm ndisasm; }; cp nasm ndisasm $R/bin/)
ex strace-6.12.tar.xz strace; (cd strace && [ -x src/strace ] || { CC="musl-gcc -static -idirafter $K" ./configure --prefix=$PFX --enable-mpers=no --disable-gcc-Werror --enable-bundled=yes && make -j8; }; cp src/strace $R/bin/)
ex file-5.46.tar.gz file
(cd file && [ -x src/file ] || { ./configure --prefix=$PFX --datadir=$PFX/share --disable-shared --enable-static --disable-zlib --disable-bzlib --disable-xzlib --disable-zstdlib --disable-lzlib && make -j8 LDFLAGS="-all-static"; }
 cp src/file $R/bin/; mkdir -p $R/share/misc; cp magic/magic.mgc $R/share/misc/)
ex ncurses-6.5.tar.gz ncurses
(cd ncurses && [ -f $W/nc/lib/libncursesw.a ] || { ./configure --prefix=$W/nc --with-default-terminfo-dir=$PFX/share/terminfo --with-terminfo-dirs=$PFX/share/terminfo:/system/share/terminfo \
   --enable-widec --without-shared --without-debug --without-ada --without-cxx --without-cxx-binding --without-manpages --without-tests --without-progs --disable-db-install --with-fallbacks=xterm-256color,xterm,linux,vt100,dumb && make -j8 && make install; })
ex nano-8.3.tar.xz nano
(cd nano && [ -x src/nano ] || { CPPFLAGS="-I$W/nc/include -I$W/nc/include/ncursesw" LDFLAGS="-static -L$W/nc/lib" ./configure --prefix=$PFX --disable-nls --disable-libmagic --enable-utf8 NCURSESW_CFLAGS="-I$W/nc/include/ncursesw" NCURSESW_LIBS="-L$W/nc/lib -lncursesw" && make -j8; }; cp src/nano $R/bin/)
cp $S/jq-linux-amd64 $R/bin/jq; chmod 755 $R/bin/jq
tar -xzf $S/ripgrep-14.1.1-x86_64-unknown-linux-musl.tar.gz -C $W && cp $W/ripgrep-14.1.1-x86_64-unknown-linux-musl/rg $R/bin/
cat > $R/bin/ldd <<'LDD'
#!/bin/sh
# ldd for kurono: every program here is static, so report the dynamic section if there is one.
[ $# -ge 1 ] || { echo "usage: ldd FILE..." >&2; exit 1; }
for f in "$@"; do
  [ $# -gt 1 ] && echo "$f:"
  if ! readelf -h "$f" >/dev/null 2>&1; then echo "	not a dynamic executable"; continue; fi
  i=$(readelf -l "$f" 2>/dev/null | sed -n 's/.*Requesting program interpreter: \(.*\)\]/\1/p')
  n=$(readelf -d "$f" 2>/dev/null | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p')
  if [ -z "$i$n" ]; then echo "	statically linked"; continue; fi
  for l in $n; do echo "	$l"; done
  [ -n "$i" ] && echo "	$i (interpreter)"
done
LDD
chmod 755 $R/bin/ldd
strip $R/bin/make $R/bin/nasm $R/bin/ndisasm $R/bin/strace $R/bin/file $R/bin/nano 2>/dev/null || true
file $R/bin/* | sed 's/,.*statically/: static/' 
echo TOOLS OK
