# sndhda on my laptop (Arrow Lake, Core Ultra 7 255HX)

This is the laptop counterpart of `kld/SOF-LAPTOP.md`: sound through the
**legacy HDA controller** path instead of the Intel DSP. The `sndhda` family
runs the unmodified `snd-hda-intel` driver, the ALSA core and the generic,
Realtek and HDMI codec drivers in a KLD container; its PCM is either played by
the family's own test client (QEMU proof) or becomes the backend of Kurono's
AudioServer (`kurono.kld.audio=1`, the task-2 bridge). The QEMU proof is in
the notes and `kld/QEMU-DRIVERS.md`; this file is what to run on the
laptop and what the log must say.

## Which controller, and why the family can take it

`snd-hda-intel`'s own `azx_ids[]` is the family's match table (built by
`kld/tools/gen_match_table.sh` from `kld-sndhda.elf --kld-ids`, so it cannot
drift from the driver). It has 149 entries and includes every recent Intel
generation:

```
sndhda 8086 7728   # Arrow Lake-H  (HDA_ARL)      <- the laptop
sndhda 8086 7f50   # Arrow Lake-S  (HDA_ARL_S)
sndhda 8086 7e28   # Meteor Lake   (HDA_MTL)
sndhda 8086 2668   # QEMU intel-hda (ICH6)
```

Confirm the id on the machine first:

```
lspci -nn -s 0:1f.3      # expect 8086:7728 (or 7f50 on an ARL-S part)
```

Then start the container with

```
kurono.kld=auto kurono.kld.take=8086:7728 kurono.kld.audio=1 kurono.sched=2
```

- `kurono.kld=auto` lets the auto matcher start the family container from that id
  table (one container per family; the native HDA driver stands down for a taken
  controller, see `src/drivers/hda.cpp` and `KldAuto::TakesDevice`).
- `kurono.kld.take=8086:7728` is the device handed over. Without it nothing is taken
  and the native HDA driver runs as before.
- `kurono.kld.audio=1` makes the container's ALSA PCM the AudioServer backend. Without
  it the container runs its own tone test instead.
- `kurono.sched=2` is required for a ring-3 container to get scheduled.

## What the log should say, in order

```
[kld-auto] ... 8086:7728 (taken: kurono.kld.take)
[kld-auto] launching /usr/bin/kld-sndhda
[kld-sndhda] init snd-pcm -> 0
[kld-sndhda] init snd-hda-codec-generic -> 0
[kld-sndhda] init snd-hda-codec-realtek -> 0     <- the ALC codec driver
[kld-sndhda] init snd-hda-codec-hdmi -> 0
[kld-sndhda] codec drivers registered=3
[kld-sndhda] init snd-hda-intel -> ... registered driver 'sndhda'
[kld-sndhda] codec ...vendor=10ec ... chip=<ALC name> preset=snd_hda_codec_realtek
[kld-sndhda] card '...' pcm found
[kld-sndhda]   unmute Master Playback Volume
[kld-sndhda]   unmute Master Playback Switch
[kld-sndhda] unmuted playback ctls=N
[kld-sndhda] prepared state=2 buf=8192 rate=48000 ch=2
[kld-sndhda] audio bridge attached
[kldaud] container attached the PCM ring: 48000 Hz s16 stereo, 64 periods of 4096 bytes
[kldaud] mixer followed the container's PCM
```

`vendor=10ec` is Realtek (`1af4` is QEMU's generic codec, which the generic
parser binds instead). After the bridge attaches, the AudioServer's active
backend follows the ring: it may start on a native backend at boot, then switch
to `kld` when the container attaches, and falls back if the container goes
away. `audio status` in the Kurono shell shows the current backend.

Prove sound with the shell's own mixer path:

```
audio status          # backend kld, ready
audio tone            # 440 Hz through AudioServer -> the container PCM
```

or play anything that uses AudioServer/PulseAudio. There is no wav on real
hardware - that check is QEMU-only (`kld/tools/wavcheck.py`).

## The PCM configuration (and a fixed roughness)

The family asks the ALSA core for **8 x 1024 frames (171 ms) at 48 kHz s16 stereo**.
If the buffer size is left to `hw_params_choose`, it picks the minimum (1024 frames,
one 21 ms period). The controller's BDL then wraps at every period, so a continuous
writer such as the bridge has to win a race at each wrap. In that setup the result was
a dropout of about 1.4 ms every 21 ms, which is audible as roughness. With 8192 frames
the writer stays ahead of the pointer. QEMU captures show a clean 440 Hz tone with no
short zero-crossing periods, in both the family tone path and the bridge. Nothing else
in the family depends on the exact size. The bridge ring is 64 x 1024-frame slots
(1.4 s), independent of this.

## What is not supported

- **Companion speaker amplifiers** (TAS2781, CS35L41: the `comp_generic_fixup`
  paths in the Realtek driver) sit on an I2C/SPI bus enumerated from ACPI. A
  container has no such bus, so `lx_sndbase.c` answers
  `hda_component_manager_init()` with `-ENODEV`; the codec driver then skips
  the companion path and initialises the plain HDA link. On a laptop whose
  internal speakers are wired through such an amp they stay silent; the
  HDA-link outputs (headphones, and speakers driven by the codec itself) work.
  Adding that amp chain is an I2C/SoundWire family, not this one.
- **Mute/mic-mute LEDs**: `CONFIG_SND_HDA_GENERIC_LEDS` is off in this family
  (turning it on would select LEDS_CLASS/NEW_LEDS, which the base
  `kld.config` keeps out). The LED fixups get `-ENODEV` and do nothing.
- **The Intel DSP**: `snd_intel_dsp_driver_probe()` answers `LEGACY` in
  `lx_sndbase.c`. That is the classic HDA-controller path. If the firmware
  leaves the controller in DSP mode and the codec does not answer, the legacy
  path cannot work; the DSP path is the `sof` family, which a container can
  build and register but cannot handshake (see `kld/SOF-LAPTOP.md`).
- No procfs, hwdep/reconfig/patch loader, OSS emulation, sequencer/timer/
  rawmidi, or jack input devices (`kld/config/sndhda.config` says why).
- One container may hold the ring; the ring is one fixed 48 kHz s16 stereo
  format, so a stream at another rate is resampled by the mixer exactly as for
  every other backend.

## If there is no sound

1. `lspci -nn -s 0:1f.3`: is the id in the family's table (above)? If not, the
   family's `--kld-ids` output says which ids the pinned driver knows; a new id
   needs no code, just the driver supporting it.
2. Did the container start (`[kld-auto] launching`) and did the probe bind? A
   container-side failure writes a reason to `/system/tmp/sndhda.result`
   (FAIL with a stage name: `open_substream`, `hw_params`, `prepare`, ...).
3. `[kld-sndhda] codec ...vendor=...`: is a codec there? `afg=0` or no codec
   line means the controller did not see a codec on the HDA link (DSP mode,
   or the link reset by the firmware).
4. `unmuted playback ctls=N` with N = 0 means the codec's mixer did not expose
   an output "Playback" control; on a Realtek codec the driver's own init
   normally does the amp setup, so check the codec line's `preset=` first. The
   unmute pass only touches output controls - `Mic`, `Capture`, `Beep` and
   `Loopback` names are skipped on purpose, so a laptop's microphone is not
   looped to the speakers at full gain - and each control it changes is logged
   by name, which is also the list to compare against `amixer -c0` on a Linux
   boot of the same machine.
5. `audio status`: is the backend `kld` and ready? Then `audio tone`. If the
   container is attached but the mixer did not switch, the log has
   `[kldtest] ... could not switch` / `[kldaud]` lines; `audio use kld` forces
   it (and stops the automatic follow).
6. A boot **without** `kurono.kld.audio=1` still uses the native HDA driver and
   is the fastest way to tell a container problem from a machine/codec problem.
