# media-av: guest audio latency rig

Measures how far behind the guest the Alpine VM's audio is.

- `kwl-gen.c` (musl-gcc -static): writes 10 ms of s16le stereo per chunk with one full scale
  click per second and a `GEN n` line on hvc0 when the click is written. Real time mode
  (default) models an app; `burst` mode writes as fast as the pipe takes it, which models a
  player that keeps its pulse buffer full (then every queue downstream sits at its cap).
- `bench.start`: goes in the guest as `/etc/local.d/90-bench.start`; reads `/root/bench.args`
  (`SECS= WAIT= MODE=fifo|pacat BURST=burst LAT=`). `fifo` writes straight into
  `/run/kurono-audio`, `pacat` goes through pulseaudio.
- `guestcp.sh` copies a file into a test copy of the Alpine image; `runav.sh` boots it in
  QEMU/KVM with an intel-hda wav capture and `kurono.vaudio.trace=1`.
- `lat.py <serial log>`: pairs each `[g@ms] GEN n` line with the host's `[vaudio-t] click n`
  and adds the ring + mixer depth; the HDA backend queue (~128 ms) is on top.

# native firefox: jit + h.264 package

- `build_ffcodecs.sh ffmpeg-5.1.11.tar.xz src/userprogs/ffcodecs`: decoders-only `libavcodec.so.59` +
  `libavutil.so.57`, shipped as `FFAVC.SO` / `FFAVU.SO` and put in `/system/lib` when firefox starts (h.264, hevc, aac, mp3, vp8/9, flac, vorbis), musl, no external libs.
- `mkffpkg.sh full2.tar firefox-esr.apk icu-libs.apk icu-data-full.apk CODECS OUT.tar`: the
  firefox package with the jit (alpine stock 140.11.0 app files over the full2 lib closure,
  icu 76, the codecs). install it as `FIREFOX.TAR` on the KURONO partition.
- `m.html`: one-shot probe page: 10M-iteration js loop, a tiny wasm module, `canPlayType`,
  then plays a clip (`m.html?clip.mp4`) and reports fps / total / dropped every 5 s to
  `/result?...` on the mirror.
- mirror: QEMU's `guestfwd=...-tcp:host:port` form carries ONE connection per boot (the first
  response closes it and later guest connections hang at connect). use
  `guestfwd=tcp:10.0.2.100:80-cmd:/path/fwd.sh` with `fwd.sh` = `exec socat - TCP:127.0.0.1:8080`.
