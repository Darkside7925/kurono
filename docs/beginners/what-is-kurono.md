# What is Kurono?

Kurono is an operating system I wrote from scratch for 64-bit x86 PCs. It is not a Linux
distro and it is not based on Linux code. The kernel, the desktop, the apps, the network
stack and most of the drivers are my own. Where it needs Linux software, it pretends to be
Linux well enough that real Linux programs run on it.

The release I'm working toward is **Kurono Kintsugi, Version 1**. It is still in progress.
Right now a large part of the work is in, but the final polish is not.

## What works today

**It boots on real hardware.** My main test machine is a Lenovo Legion Pro 7 (Intel Arrow
Lake-HX). It boots there through EFI. For virtual machines there is a GRUB ISO.

**It has a desktop.** Compositing window manager, menu bar and dock, lock screen, a
control center (Wi-Fi, volume, brightness, night light, power actions, media controls),
notifications, window snapping, Alt+Tab with live thumbnails and Super+D for show desktop.
There is one system clipboard shared by native apps, Wayland apps and the Alpine guest,
with a Super+V history popup.

**It has its own apps.** Calculator, text editor (tabs, syntax highlighting, regex find
and replace), files, task manager, media player, video player, terminal and settings. Most
of them can run as separate ring-3 programs built on the kui toolkit, which is the
direction everything is going. There are also in-kernel fallback versions.

**It runs Linux programs.** The Linux ABI layer runs unmodified Firefox (it loads real
websites, but heavy sites are slow and sometimes flaky), BusyBox, and a set of recovery
tools like `ntfsfix` and `e2fsck`. Linux apps talk to Kurono through a built-in Wayland
server.

**It has its own hypervisor.** Alpine Linux runs inside it and can launch apps that show
up on the Kurono desktop. Debian is still being tested.

**It has a real security model.** Programs run as a normal user. Anything that touches
system paths, raw disks, other users' processes or the driver broker asks for approval.
The approval prompt (KSA) is drawn from inside an isolated hypervisor context so a
compromised kernel can't fake a click. `ken` is the sudo of Kurono.

**It has real drivers.** NVMe, SATA/AHCI, USB (xHCI, including hubs), Intel and igc and
e1000 network cards, Wi-Fi, Intel display with multiple monitors, HDA and USB audio.

**It can run unmodified Linux drivers.** KLD loads a Linux driver (I've done e1000e) as an
untrusted ring-3 process that talks to the hardware only through a kernel broker.

**It uses all the cores if you ask.** The new scheduler mode (`kurono.sched=2`) spreads
tasks over all your CPU cores. `/proc` is real now, so `ps` and `top` work.

## What is not ready

Here are the known rough edges:

- **Intel GPU acceleration** (hardware cursor plane, zero-copy present, damage-only
  wallpaper) sits behind flags and is **off by default**. It is still being tested on real
  hardware. An early version broke the desktop on my laptop, so keep it off unless you are
  testing it.

## Why "Kintsugi"?

This release goes back through the parts that were broken (scheduler, memory bugs, input,
security) and fixes them properly instead of working around them.

## Next

Try it: `try-in-a-vm.md`.
