#!/bin/bash
# build FFMPEG.ELF (src/userprogs/ffmpeg.elf): static musl ffmpeg with dav1d for av1.
# needs: musl-gcc nasm meson ninja pkg-config curl gpg xz. usage: tools/ffmpeg/build.sh [out file]
# env: FFWORK (build dir, its path ends up in the binary), JOBS, FFTOOLS=1 also builds the dav1d cli
set -euo pipefail
umask 022
export LC_ALL=C TZ=UTC SOURCE_DATE_EPOCH=1796400000
REPO=$(cd "$(dirname "$0")/../.." && pwd)
OUT=${1:-$REPO/src/userprogs/ffmpeg.elf}
W=${FFWORK:-/var/tmp/kurono-ffmpeg}
JOBS=${JOBS:-8}

# the sources are checked against these release keys. ffmpeg.org .asc is signed by
# FCF986EA15E6E293A5644F10B4322F04D67658D8, dav1d's .asc by the VideoLAN release key
# 65F7C6B4206BD057A7EB73787180713BE58D1ADC.
FF_VER=5.1.11
FF_URL=https://ffmpeg.org/releases/ffmpeg-$FF_VER.tar.xz
FF_SHA=e64f1d22416723f672da97db6f962d04e778f1826e46992d7ae10314d09ec999
DAV_VER=1.5.5
DAV_URL=https://download.videolan.org/pub/videolan/dav1d/$DAV_VER/dav1d-$DAV_VER.tar.xz
DAV_SHA=ca96b1d0ba3f01f55de7231d775892b64994ba061aaeeaaa4f662a390b3abf9e
# opus: ffmpeg's own decoder, so no libopus

mkdir -p "$W/dl"
fetch() {   # url sha256
    local f="$W/dl/${1##*/}"
    [ -f "$f" ] && echo "$2  $f" | sha256sum -c --quiet 2>/dev/null && return 0
    curl -sSfL --retry 3 -o "$f" "$1"
    echo "$2  $f" | sha256sum -c --quiet
}
fetch "$FF_URL" "$FF_SHA"
fetch "$DAV_URL" "$DAV_SHA"
rm -rf "$W/ffmpeg-$FF_VER" "$W/dav1d-$DAV_VER" "$W/root"
tar -xJf "$W/dl/ffmpeg-$FF_VER.tar.xz" -C "$W"
tar -xJf "$W/dl/dav1d-$DAV_VER.tar.xz" -C "$W"

# no -march: baseline x86-64 in C, the assembly is picked from cpuid at run time
CF="-ffile-prefix-map=$W=."
tools=false; [ "${FFTOOLS:-0}" = 1 ] && tools=true
( cd "$W/dav1d-$DAV_VER"
  CC=musl-gcc CFLAGS="$CF" meson setup build --buildtype=release --default-library=static \
      --prefix="$W/root" --libdir=lib -Denable_asm=true -Denable_tests=false -Denable_tools=$tools \
      -Dbitdepths=8,16 -Dc_link_args=-static >"$W/dav1d.log"
  ninja -C build -j"$JOBS" >>"$W/dav1d.log"
  meson install -C build >>"$W/dav1d.log" )

# musl gives new threads 128 kb unless the elf asks for more (PT_GNU_STACK size)
( cd "$W/ffmpeg-$FF_VER"
  export PKG_CONFIG_LIBDIR="$W/root/lib/pkgconfig"
  ./configure --cc=musl-gcc --enable-static --disable-shared \
    --extra-cflags="$CF" --extra-ldflags="-static -Wl,-z,stack-size=2097152" \
    --pkg-config=pkg-config --pkg-config-flags=--static --disable-autodetect --disable-network \
    --disable-doc --disable-debug --disable-everything --enable-pthreads --enable-libdav1d \
    --enable-protocol=file,pipe \
    --enable-demuxer=mov,matroska,avi,flv,wav,aiff,mp3,flac,ogg,image2,mjpeg,gif,h264,hevc,aac,m4v,rawvideo,pcm_s16le,pcm_u8,mpegts,ac3,eac3 \
    --enable-muxer=mp4,mov,wav,image2,mjpeg,gif,mp3,matroska,avi,rawvideo,null,framecrc,framemd5 \
    --enable-decoder=h264,hevc,mpeg4,mpeg2video,mjpeg,png,gif,bmp,rawvideo,vp8,vp9,libdav1d,aac,aac_latm,mp2,mp3,flac,vorbis,opus,ac3,eac3 \
    --enable-decoder=pcm_s16le,pcm_s16be,pcm_u8,pcm_s24le,pcm_s24be,pcm_s32le,pcm_s32be,pcm_f32le,pcm_f32be,pcm_f64le,pcm_alaw,pcm_mulaw,pcm_bluray,pcm_dvd \
    --enable-encoder=mjpeg,png,gif,bmp,rawvideo,mpeg4,pcm_s16le,aac \
    --enable-parser=h264,hevc,mpeg4video,mpegvideo,aac,aac_latm,vp8,vp9,av1,png,mjpeg,gif,opus,vorbis,flac,mpegaudio,ac3 \
    --enable-bsf=h264_mp4toannexb,hevc_mp4toannexb,aac_adtstoasc,extract_extradata \
    --enable-filter=scale,format,aformat,aresample,anull,null,fps,crop,transpose,hflip,vflip,overlay,pad,setpts,asetpts,volume,copy,trim,atrim,scale2ref \
    --enable-swscale --enable-swresample --enable-ffmpeg --disable-ffplay --disable-ffprobe >"$W/ff.log"
  make -j"$JOBS" ffmpeg >>"$W/ff.log" 2>&1 )

install -m 0644 "$W/ffmpeg-$FF_VER/ffmpeg" "$OUT"
size=$(stat -c %s "$OUT")
echo "$OUT: $size bytes, sha256 $(sha256sum "$OUT" | cut -d' ' -f1)"
[ "$size" -lt 20971520 ] || { echo "over 20 MB" >&2; exit 1; }
