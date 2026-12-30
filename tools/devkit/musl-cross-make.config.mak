TARGET = x86_64-linux-musl
GCC_VER = 14.3.0
LINUX_VER = 6.15.7
COMMON_CONFIG += --disable-nls CFLAGS="-O2 -g0" CXXFLAGS="-O2 -g0" LDFLAGS="-s -static"
GCC_CONFIG += --enable-languages=c,c++ --disable-multilib --disable-libquadmath --disable-libsanitizer --disable-libitm --disable-libvtv --disable-libgomp --disable-libssp --disable-lto --disable-plugin --enable-default-pie=no
OUTPUT ?= $HOME/kw/devkit/work/toolchain
COMMON_CONFIG += CC="x86_64-linux-musl-gcc -static --static" CXX="x86_64-linux-musl-g++ -static --static"
