# Boot Kurono on real hardware (safely)

Kurono does boot on real machines. My test machine is a Lenovo Legion Pro 7 with an
Intel Arrow Lake-HX CPU. That is the one I can vouch for. An Asus laptop with a Core
i5-1240P has run it from a stick too. Other machines might work and might not. Read this
whole page first.

**Know the risk before you start:** this is a hobby OS with a lot of drivers that I could only
test on two laptops. The worst realistic outcome is that it hangs or shows a black screen and
you reboot. I have built in a disk guard to make it hard for Kurono to write to the wrong disk,
but "hard" is not "impossible". Back up anything you care about, and do not test on a machine
you cannot afford to fiddle with.

## What protects your disks

Every write to an NVMe, SATA or USB drive is compared with a table of the partitions that
belong to other systems, and refused if it touches one. That is always on. A disk whose
partition table can't be read is read-only as a whole. Only `kurono.foreignwrite=1` turns
this off, and you don't want that.

If you want to be stricter, turn on **Settings > Storage > Disk write guard**, or boot with
`kurono.diskguard=1`. Then nothing outside Kurono's own files is written at all, which also
means you can't install.

Kurono saves its own files into that `KURONO` partition. If there isn't one, nothing gets
persisted and it just runs from RAM.

## Safest way to try it

Use a **USB stick** and don't install anything.

1. Build the stick image. It holds the live system and the installer:
   ```bash
   cd src && KURONO_KERNEL_BASE=0x14000000 make -j$(nproc) usbimg USB_SETUP=1 USB_KFS_MB=1536
   ```
2. Write it to a USB stick of 4 GB or more:
   ```bash
   sudo dd if=../build/kurono-usb.img of=/dev/sdX bs=4M status=progress conv=fsync
   ```
   Double check `/dev/sdX` with `lsblk` first. Getting that wrong wipes the wrong disk.
   On Windows, balenaEtcher does the same.
3. Reboot, open the firmware boot menu (usually F12 or similar), and pick the USB stick
   in **UEFI** mode.
4. Wait for the first page and choose **Try live mode**. In live mode every write to a
   drive inside the machine is refused.

If the screen is black or it hangs, hold the power button, start again and pick a lower
**Try live mode** line in the first menu. Each one leaves out more of the experimental
parts.

## Things that matter on hardware

- **UEFI only.** Turn off Secure Boot (the loader isn't signed).
- **Keyboard and mouse:** USB works (xHCI). Hubs are new and **untested on real
  hardware**, so if you only have a keyboard behind a hub, plug it directly into the
  machine. PS/2 laptop keyboards and touchpads work too.
- **Graphics:** the framebuffer from the firmware is used. Intel display works,
  including more than one monitor. Hybrid laptops (Intel + NVIDIA) show output through
  the Intel GPU first.
- **Network:** Intel wired cards work with Kurono's own drivers. Wi-Fi goes through Linux's
  drivers. The one in my laptop is Intel's BE200, and it works. The others are built in but
  I have no card to test them with.
- **Cores:** all of them are used, 20 on my laptop. `kurono.maxcpus=N` limits it if you
  need to find a problem.

## GPU acceleration test build

Intel GPU acceleration is off by default because it is still being tested on real
hardware. There's a separate EFI loader for it that is never the default boot entry:

```bash
cd src && make gpu-efi        # -> build/boot/kurono_efi_gpu.efi
```

Copy that file next to the normal loader on your ESP as `EFI/KURONO/GPUTEST.EFI` and pick
it from the boot menu. It adds `kurono.wpdamage=1 kurono.igpu.accel=1
kurono.igpu.zerocopy=1`. If your screen goes wrong, reboot and pick the normal entry.
Details in `../developers/boot-flags.md`.

## If something goes wrong

- Black screen: try the lower "Try live mode" lines in the start menu.
- Hang during boot: a serial port log is the best data. If you don't have one, a photo of
  the last text on screen still helps. Open an issue with your machine model.
- Keyboard dead at the login or the approval prompt: use `kurono.autologin=1`, and try a
  different USB port.
