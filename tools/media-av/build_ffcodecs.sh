#!/bin/bash
# build_ffcodecs.sh SRC_TARBALL OUTDIR
# decoders-only ffmpeg for firefox's FFmpegRuntimeLinker: libavcodec.so.59 +
# libavutil.so.57 (ffmpeg 5.1.x), built with the host musl-gcc. firefox dlopens
# these by soname from LD_LIBRARY_PATH (/system/lib), which gives it h.264,
# hevc, aac and mp3 (its bundled ffvpx only has vp8/vp9/av1/opus/flac/mp3).
#
# NEEDED says "libc.so" (debian's musl has no soname). musl's loader treats
# libc.so as itself, so this loads under the bundled ld-musl-x86_64.so.1.
# no external libraries, x86 asm on with runtime cpu detection. ~6 MB.
#
# source: https://ffmpeg.org/releases/ffmpeg-5.1.11.tar.xz  (LGPL-2.1-or-later)
# the same tarball as tools/ffmpeg/build.sh (sha256 checked here too). the result is kept in
# src/userprogs/ffcodecs/ and shipped as FFAVC.SO + FFAVU.SO.
set -euo pipefail
SRC=${1:?ffmpeg-5.1.x.tar.xz}; OUT=${2:?outdir}
echo "e64f1d22416723f672da97db6f962d04e778f1826e46992d7ae10314d09ec999  $SRC" | sha256sum -c --quiet
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
tar xJf "$SRC" -C "$W"; cd "$W"/ffmpeg-*
./configure --prefix="$W/inst" --cc=musl-gcc --enable-shared --disable-static --enable-pic \
  --disable-programs --disable-doc --disable-everything --disable-autodetect --disable-network --disable-iconv \
  --disable-avdevice --disable-avformat --disable-swscale --disable-avfilter --disable-postproc --disable-swresample \
  --enable-decoder=h264,hevc,aac,aac_latm,aac_fixed,mp3,mp3float,mp2,mp2float,flac,vorbis,vp8,vp9 \
  --enable-parser=h264,hevc,aac,aac_latm,mpegaudio,flac,vorbis,vp8,vp9 \
  --enable-bsf=h264_mp4toannexb,hevc_mp4toannexb,vp9_superframe_split \
  --enable-x86asm --enable-runtime-cpudetect --extra-cflags=-O2 >/dev/null
make -j"$(nproc)" >/dev/null && make install >/dev/null
mkdir -p "$OUT"
cp -L "$W"/inst/lib/libavcodec.so.59 "$W"/inst/lib/libavutil.so.57 "$OUT"/
strip --strip-unneeded "$OUT"/libavcodec.so.59 "$OUT"/libavutil.so.57
ls -la "$OUT"
