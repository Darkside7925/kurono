# Status

29 December 2026, version 0.7.9. Kintsugi, the first release, will be 1.0.

This page says what works, where it was tried, and what is missing. "Laptop" is the Lenovo Legion Pro 7 Kurono is developed on. "Asus" is a second laptop with a Core i5-1240P that runs Kurono from its own drive, next to Windows. "VM" means QEMU with KVM.

## What works

| Part | Tried on | Notes |
| --- | --- | --- |
| Start from UEFI, all cores | laptop, Asus, VM | 20 and 16 threads |
| Desktop at the panel's own size | laptop, VM | 2560x1600 at 240 Hz on the laptop, drawn by the processor |
| NVMe, USB, keyboard, mouse | laptop, VM | USB sticks and keyboard on the Asus too |
| Files on ext4 | laptop, Asus, VM | with a journal, tested by cutting the power in the middle of writes |
| Wi-Fi, Intel BE200 | laptop | Linux's `iwlwifi` in its own process, WPA2 |
| Wi-Fi, MediaTek MT7921 | Asus | Linux's `mt7921e` in its own process, connected for six hours without a break |
| Touchpad, webcam | laptop | Linux's drivers, each in its own process |
| Firefox 153 | laptop, Asus, VM | without its sandbox. Sharing the screen in a call works on the laptop |
| Claude Code, OpenCode, Git, curl, bash | laptop, VM | the ordinary Linux builds |
| Hypervisor under Kurono | Asus, VM | off unless it is asked for |
| Alpine 3.23 and Debian 13 as guests | VM | a fix for a start that hangs on the laptop is waiting for its first run there |
| Updates over the internet | Asus, VM | signed, tried once before they stay |
| Giving the files more room | Asus, VM | tested with the power cut at every step |
| Live mode and setup on one stick | Asus, VM | installing next to Windows and Linux leaves their partitions unchanged, compared byte by byte |

## What is missing

- Networks that offer only WPA3.
- 3D acceleration. The drivers for Intel's 3D engine and for NVIDIA cards are built, but have only met simulated cards.
- The laptop's battery level.
- Any test on an AMD machine. Guests also need an Intel processor for now.
- Touchpads other than the laptop's own.
- Sound from Linux guests.
- Secure Boot. It has to be off.
- Firefox's sandbox.

## Known problems

- When the partition with your files is completely full, it can become read-only until the next start.
- On the Asus, parts of the screen sometimes keep an old picture until the pointer passes over them.
- `kpkg` only knows the newest packages after `kpkg sync`.
- One way of taking over the machine's power control, `kurono.acpimode=1`, stopped the laptop after nine seconds. It is off by default.
- Installs from before December 2026 may still keep their files in KFS, the stopgap before ext4. Settings > Storage moves them.

## Where to look

[README](README.md) explains how it all works. [Boot on hardware](docs/beginners/boot-on-hardware.md) comes before trying it on a real machine, and the [roadmap](docs/roadmap.md) says what is next. The history is in the commits.
