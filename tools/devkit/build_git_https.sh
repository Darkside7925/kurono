#!/bin/bash
# build_git_https.sh - static musl git (with the https transport), git-remote-https and curl.
# host: Debian with musl-tools. output: $OUT/{git,git-remote-http,curl}.
set -e
D=${D:-$HOME/kw/devkit}; S=$D/src; W=$D/work; OUT=$D/out; P=$W/prefix_mbed
mkdir -p $W $OUT $P; cd $W
export CC="musl-gcc -static -O2" CFLAGS="-O2 -fPIC" 
ex() { [ -d $W/$2 ] || { mkdir $W/$2.tmp; tar -C $W/$2.tmp -xf $S/$1 --strip-components=1; mv $W/$2.tmp $W/$2; }; }
# musl-gcc finds only musl's own include dir; kernel headers are needed by openssl/git
mkdir -p $P/kinc; for d in linux asm asm-generic; do rm -f $P/kinc/$d; if [ -e /usr/include/x86_64-linux-gnu/$d ]; then ln -s /usr/include/x86_64-linux-gnu/$d $P/kinc/$d; else ln -s /usr/include/$d $P/kinc/$d; fi; done
export CC="musl-gcc -static -O2 -I$P/kinc"
ex zlib-1.3.1.tar.gz zlib;  (cd zlib && [ -f $P/lib/libz.a ] || { CC="musl-gcc -O2" ./configure --static --prefix=$P && make -j20 && make install; })
# TLS: mbedTLS 3.6 LTS. it is dual Apache-2.0 / GPL-2.0-or-later, so git-remote-http
# (git is GPL v2 only) can link it; OpenSSL 3 (Apache-2.0 only) cannot be.
ex mbedtls-3.6.2.tar.bz2 mbedtls
(cd mbedtls && [ -f $P/lib/libmbedtls.a ] || { make -j20 -C library CC="$CC" AR=ar CFLAGS="-O2 -I../include" static && mkdir -p $P/include $P/lib && cp -r include/mbedtls include/psa $P/include/ && cp library/libmbedtls.a library/libmbedx509.a library/libmbedcrypto.a $P/lib/; })
ex curl-8.11.1.tar.xz curl
(cd curl && [ -f $P/lib/libcurl.a ] || { ./configure --prefix=$P --disable-shared --enable-static --with-mbedtls=$P --without-openssl --with-zlib=$P \
   --with-ca-bundle=/etc/ssl/certs/ca-certificates.crt --without-libpsl --without-brotli --without-zstd --without-nghttp2 --without-libidn2 --without-libssh2 --without-librtmp \
   --disable-ldap --disable-ldaps --disable-ftp --disable-file --disable-dict --disable-telnet --disable-tftp --disable-pop3 --disable-imap --disable-smtp --disable-gopher --disable-mqtt --disable-rtsp --disable-smb --disable-docs --disable-manual --disable-ipv6 --disable-threaded-resolver --disable-unix-sockets \
   CC="$CC" LDFLAGS="-static" PKG_CONFIG=false && make -j20 && make install; })
(cd curl && rm -f src/curl && make -C src LDFLAGS="-all-static -L$P/lib" >/dev/null)
cp curl/src/curl $P/bin/curl
cp $P/bin/curl $OUT/curl && strip $OUT/curl
ex git-2.47.3.tar.xz git
(cd git && make -j20 NO_OPENSSL=1 NO_EXPAT=1 NO_GETTEXT=1 NO_PERL=1 NO_PYTHON=1 NO_TCLTK=1 NO_ICONV=1 NO_REGEX=NeedsStartEnd NO_INSTALL_HARDLINKS=1 \
   CC="$CC" CURL_CONFIG=$P/bin/curl-config CURLDIR=$P CURL_LDFLAGS="-L$P/lib -lcurl -lmbedtls -lmbedx509 -lmbedcrypto -lz" CFLAGS="-O2 -I$P/include" LDFLAGS="-static -L$P/lib" prefix=/usr \
   git git-remote-http git-sh-i18n--envsubst 2>&1 | tail -5)
cp git/git $OUT/git; cp git/git-remote-http $OUT/git-remote-http; strip $OUT/*
ls -la $OUT
