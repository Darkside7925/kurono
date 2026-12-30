#!/bin/bash
# mkffpkg.sh FULL2_TAR STOCK_APK ICU_LIBS_APK ICU_DATA_APK CODEC_DIR PULSE_DIR OUT_TAR Builds a
# Firefox package with the JIT. It takes Alpine's stock firefox-esr 140.11.0 app files and puts them
# on top of the library closure of the full2 tar.
set -euo pipefail
FULL2=${1:?}; APK=${2:?}; ICUL=${3:?}; ICUD=${4:?}; CODECS=${5:?}; PULSE=${6:?}; OUT=${7:?}
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
mkdir -p "$W/pkg" "$W/st" "$W/icu"
tar xf "$FULL2" -C "$W/pkg"
tar xzf "$APK" -C "$W/st" 2>/dev/null || true
tar xzf "$ICUL" -C "$W/icu" 2>/dev/null || true
tar xzf "$ICUD" -C "$W/icu" 2>/dev/null || true
F=$W/pkg/firefox; ST=$W/st/usr/lib/firefox-esr
for f in libxul.so libgkcodecs.so liblgpllibs.so libmozavcodec.so libmozavutil.so libmozgtk.so \
         libmozsandbox.so libmozsqlite3.so libmozwayland.so omni.ja application.ini platform.ini \
         glxtest vaapitest pingsender dependentlibs.list; do
  cp -f "$ST/$f" "$F/$f"
done
cp -f "$ST/browser/omni.ja" "$F/browser/omni.ja"
cp -f "$ST/firefox-esr" "$F/firefox"; cp -f "$ST/firefox-esr" "$F/firefox-bin"
cp -f "$ST"/gmp-clearkey/0.1/* "$F/gmp-clearkey/0.1/"
mkdir -p "$F/distribution"; cp "$ST/distribution/distribution.ini" "$F/distribution/"
rm -f "$F/greprefs.js"                       # full2's loose copy; the stock omni.ja has its own
for l in libicuuc.so.76 libicui18n.so.76 libicudata.so.76; do cp -L "$W/icu/usr/lib/$l" "$F/lib/$l"; done
cp "$W/icu/usr/share/icu/76.1/icudt76l.dat" "$F/icudt76l.dat"
cp -L "$CODECS/libavcodec.so.59" "$CODECS/libavutil.so.57" "$F/lib/"
PULSELIBS="libpulse.so.0 libpulse-simple.so.0 pulseaudio/libpulsecommon-17.0.so libsndfile.so.1 libasyncns.so.0
  libFLAC.so.12 libogg.so.0 libvorbis.so.0 libvorbisenc.so.2 libopus.so.0 libmpg123.so.0 libmp3lame.so.0"
for l in $PULSELIBS; do cp -L "$PULSE/usr/lib/$l" "$F/lib/$(basename $l)"; done
for l in libicuuc.so.76 libicui18n.so.76 libicudata.so.76 libavcodec.so.59 libavutil.so.57 $(for l in $PULSELIBS; do basename $l; done); do
  echo "/apps/firefox/lib/$l" >> "$F/firefox-deps.manifest"
done
# ustar, root-owned, symlinks resolved: what pkgmgr's tar reader expects
( cd "$W/pkg" && python3 -I -c '
import tarfile,sys
def f(t): t.uid=t.gid=0; t.uname=t.gname="root"; return t
with tarfile.open(sys.argv[1],"w",format=tarfile.USTAR_FORMAT,dereference=True) as t: t.add("firefox",filter=f)
' "$OUT" )
ls -la "$OUT"
