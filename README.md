# Kurono

<p align="center"><img src="docs/media/boot.webp" width="100%" alt="Recording of Kurono starting: the emblem is traced, drops, breaks, joins again and opens onto the desktop"></p>

Kurono is an operating system for x86-64 PCs. It starts from UEFI, takes over the machine and runs directly on the hardware, with no other system underneath. The kernel, the compositor, the desktop and the applications are its own.

Programs built for Linux run on it as ordinary processes, Firefox and Claude Code among them. Linux hardware drivers run on it too, each one in a process of its own, outside the kernel. This is version 0.7.9. The first release, Kintsugi, will be 1.0.

[On real hardware](#on-real-hardware) · [The desktop](#the-desktop) · [How it fits together](#how-it-fits-together) · [How it works](#how-it-works) · [Six bugs](#six-bugs) · [Run it](#run-it) · [What is missing](#what-is-missing) · [Where next](#where-next)

## On real hardware

Kurono is developed on a laptop and for it: a Lenovo Legion Pro 7 with a 20-core Core Ultra 7 255HX and 32 GB of memory.

| Part | Runs through |
| --- | --- |
| Processor | Kurono's scheduler, on all 20 cores |
| Screen, 2560x1600 at 240 Hz | Kurono's display code, on Intel graphics |
| NVMe drive, USB, keyboard | Kurono's own drivers |
| Wi-Fi, Intel BE200 | Linux's `iwlwifi`, in its own process |
| Touchpad | Linux's I2C HID driver, in its own process |
| Webcam | Linux's `uvcvideo`, in its own process |

At 240 Hz, a frame has to be finished in 4.17 ms. These are the 933,357 frames the laptop logged in three sessions on 26 and 27 December 2026, with Firefox, terminals and windows being dragged around:

| Frame finished in | Frames | Share |
| --- | --- | --- |
| under 2 ms | 731,646 | 78.39% |
| 2 to 4.17 ms | 164,667 | 17.64% |
| longer, a missed refresh | 37,044 | 3.97% |

Across all three sessions, 96.03% of frames finished within 4.17 ms, and 3.97% missed the refresh. The average was 1.30 ms. The longest slow stretch, about 35 seconds in the third session, came from the app store measuring its text again for every frame, and that is fixed. While a window is dragged across the screen, Kurono draws 240 pictures a second: 790 in the 3.3 seconds of the longest drag. All of it is drawn by the processor, without the graphics chip's 3D engine.

### A second laptop

On 29 December, Kurono started on a machine it had never seen: an Asus laptop with a Core i5-1240P and 8 GB of memory, first from a USB stick, later from its own drive next to Windows. All 16 threads came up. So did Kurono's own hypervisor, which had only ever run inside virtual machines before that night.

It found three faults no test had shown.

The Wi-Fi driver stopped at a function Kurono had left empty. With that filled in, the MediaTek card joined the network and stayed on it for the six hours the laptop was left running.

The system lost the stick it was running from. The same failure came up in a VM with a stick that stops answering for some seconds, which cheap ones do while they write. Kurono gave up after less than one, then asked the USB controller for a reset it cannot accept in that state. It now waits up to 30 seconds and stops the transfer properly first.

The last one was a button in the setup. It gave all the free space to the system and left 64 MB for files, so Firefox did not fit. The same evening the laptop fetched its first update over the internet, with a page in Settings that moves the border between the two partitions. It copies the files, compares every byte and changes the partition table last, so a power cut leaves either the old state or the new one.

Its touchpad has no driver yet, and parts of its screen sometimes keep an old picture until the pointer passes over them.

## The desktop

Besides its standard look, Kurono ships six themes, each in light and dark. They change the shape of the windows, the place of the dock and the way things move. This recording walks through all of them:

<p align="center"><img src="docs/media/themes.webp" width="100%" alt="Recording: the Kurono desktop switches through its six themes, Ink and Mist, Press, Still, Signal, Sorbet and Observatory, in light and dark"></p>

And here are Git, curl and Claude Code answering in Kurono's own terminal. `uname` reports a Linux version because programs ask for one. No Linux kernel is running.

<p align="center"><img src="docs/media/desktop.webp" width="100%" alt="Recording: uname, git, curl and claude print their versions in the Kurono terminal, then a clock window opens, Alt+Tab switches windows and the workspace overview appears"></p>

## How it fits together

This is the laptop starting on 26 December, cut down to a few lines of its log. The number in front is milliseconds since the scheduler took over.

```
[0] [GUIProcess] online
[1] [NetworkProcess] online
[1] [AudioProcess] online
[1] [kui] ring-3 apps published under /system/apps
[28] [LinuxSyscall] Created process: i2chid pid=101
[2029] [LinuxSyscall] Created process: uvc pid=115
[3524] [LinuxSyscall] Created process: iwlwifi pid=127
[5716] [LinuxSyscall] Created process: terminal pid=147
```

The first lines are the kernel's own services: the compositor, the network stack and sound. Below them, the touchpad driver is process 101, the webcam driver is 115 and the Wi-Fi driver is 127. They sit in the same list as the terminal, because to the kernel they are programs like any other. Each has its own memory and can be stopped without a restart.

A web page shows how the parts work together. The Wi-Fi card writes the packet into memory that belongs to process 127, and the IOMMU makes sure it can write nowhere else. The driver hands the packet to the kernel's TCP/IP code, and Firefox reads it with the same system call it would use on Linux. Firefox then draws into a buffer and passes it to the Wayland server. The compositor copies the parts that changed to the screen.

Kernel code is linked at `0xffff800000000000`. All physical memory is mapped a second time at `0xffffa00000000000`, so the kernel reaches any page by adding one constant. Programs live below `0x800000000000`.

## How it works

### Linux programs

A Linux program reaches its kernel through system calls: numbered requests to open a file, map memory or start a thread. Kurono answers those numbers itself. There is no emulator in between, and the machine code of the program runs directly on the processor.

Getting the numbers right is the easy half. Real programs lean on behavior: which sleeping thread a futex wakes, what a child shares with its parent after `fork`, what `poll` returns when a socket closes underneath it. Claude Code is a 300 MB executable with its own garbage collector, and getting it to run exposed a string of kernel bugs. Graphical programs talk to a Wayland server inside the compositor, so a Firefox window moves, snaps and shares the clipboard like any other.

### Drivers

Most systems run hardware drivers with full kernel privilege. Drivers are also where the mistakes are: a [study of Linux and OpenBSD](https://www.read.seas.harvard.edu/~kohler/class/aosref/chou01empirical.pdf) found error rates up to three to seven times higher there than in the rest of the kernel.

Kurono compiles Linux's own driver source and runs each driver as a separate ring 3 process, called a container. The kernel's broker grants it the registers and interrupts of one device. The IOMMU, the hardware that translates memory access by devices, confines that device to the memory its driver was given. If the machine has no working IOMMU, the drivers still run, as they would on any other system, and Kurono says once that nothing confines them. `kurono.kld.iommu=strict` keeps them off instead.

The supervisor watches Wi-Fi and touchpad drivers by default. A container that crashes, or stays silent for 30 seconds, is torn down and started again after one second, then after four. If both restarts fail, the driver is left off and the system carries on without it.

The current build packs 35 containers for Wi-Fi, Ethernet, graphics, audio, USB, Bluetooth and storage. Intel's `iwlwifi` drives a physical BE200 card this way.

### Cores and locks

Kurono began with one global lock around its system calls. That is the simplest correct design, and it makes a 20-core machine do kernel work one core at a time. It is being replaced by locks that each protect one structure. Memory, for example, is guarded by 64 locks, and a program's address space decides which one it uses.

Moving the desktop's frame loop off the global lock cut its use over 300 seconds of Firefox from 305,000 acquisitions to 37,000, and the time it was held from 1,337 ms to 154 ms.

More locks bring a new danger: two cores that each hold what the other needs will wait forever. Kernel locks are therefore ranked in [LOCK_ORDER.md](src/linux/LOCK_ORDER.md), and a core may only take locks further down the list than the ones it holds. Boot with `kurono.lockcheck=1` and the kernel checks that rule while it runs.

### Frames

The compositor records which rectangles changed, redraws those, and skips whatever is hidden behind an opaque window. Moving windows follow spring curves computed in advance. A spring advances once per frame, so the area it will touch is known before drawing begins. Large copies are split with an idle core.

The numbers for the laptop are [at the top](#on-real-hardware).

### Memory

Seventeen system programs and libraries, 26 MB in all, stay on the drive until something opens them. At boot each gets a file entry with a name, a size and a disk location. That lowers memory use at the desktop from 146 MB to 120 MB in a test with 2 GB of memory. `kurono.kasset.lazy=0` loads them all at boot, if you want to measure the difference yourself.

### Storage

Your files live on ext4. Setup formats a partition for them in free space, and because it is ordinary ext4, any Linux can open it too. The driver and the formatter are part of the kernel. Home folders, applications and settings are all on that partition, and files are read from it as they are needed.

Changes to the file system's structure go through a journal. They are collected into one transaction, which is written after a second at the latest. If the power fails, the next start replays the journal. The test tools check this by cutting the power in the middle of writing, of installing, and of moving files between disks.

Below the file systems sits a second guard. By default, every write to a drive is compared with a table of partitions that belong to other systems, and refused if it touches one. A disk whose partition table cannot be read becomes read-only. This check does not trust Kurono's own code either.

### Updates

An update comes over the internet as one signed set, and its kernel starts in a trial slot. If it does not reach the desktop, the next boot returns to the old one. Packages come from a list signed with Ed25519 that carries a SHA-256 for every 4 MiB of every package, checked before a byte is unpacked. A list older than the last one accepted is refused, so nobody can push a machine back to a version with a known hole.

### The guest

For software that wants a complete Linux, Kurono has its own hypervisor. It runs Alpine 3.23 or Debian 13 in the background, and the guest's windows open on the Kurono desktop next to native ones.

## Six bugs

Six of the harder ones. Most of the fixes keep the old behavior behind a boot flag, so the bug can be brought back on purpose and the fix proven again.

<details>
<summary><b>Half an address</b> · it only happened on the laptop</summary>

```cpp
lock_space(task ? task->address_space : 0);
```

`address_space` had become a small wrapper type, and the `0` next to it is an `int`. The compiler settled on `int` for both sides and dropped the upper 32 bits. The crash record from the laptop has both values:

```
reason Page Fault (#PF) (stop 0xE, vector 14)
cr3    0x15172E000        the address space in use
rbp    0x5172E000         the one the lock was chosen for
```

That is lock 51 where lock 58 was needed.

Below 4 GB the two values are equal, and a test machine with little memory never goes above it. The laptop has 32 GB. The mistake was in 35 places. It no longer compiles, and `kurono.pmmhigh=4` now makes any machine use high memory first. ([`scheduler.h`](src/proc/scheduler.h))
</details>

<details>
<summary><b>Off the stack too early</b> · jumps to address 0x3</summary>

A core that switches away from a thread keeps using that thread's kernel stack until its very last instruction. Kurono announced "this thread is free" a moment before that. Another core could pick the thread up and write to the stack while the first was still leaving on it. The first core then returned through a torn frame, to address `0x3`.

The announcement now comes after the stack pointer has moved. A torture test crashed 4 times in 40 before, 0 in 40 after. Bring it back with `kurono.schedrel=0`.
</details>

<details>
<summary><b>Nineteen cores out of twenty</b> · a child process wrote into its parent</summary>

After `fork`, parent and child share memory until one of them writes. The processor enforces that for the kernel only when a bit called `CR0.WP` is set. Firmware had set it on the first core. The other nineteen started without it, so a system call on behalf of the child wrote straight into the parent's pages.

In a test, 8 of 8 system calls leaked. Kurono now sets the bit on every core itself. Bring it back with `kurono.wp=0`.
</details>

<details>
<summary><b>The next page over</b> · Firefox lost its environment</summary>

Starting a program copies a piece of the parent's stack, one page at a time. The copy measured each piece from where it was writing and forgot that the source did not begin on a page boundary. Every piece ran past its page into whatever physical memory came next. That was harmless while memory was tidy, and garbage once Claude Code had fragmented it.

A hardware watchpoint caught the write in the act. Firefox failed 4 of 12 starts before, 0 of 13 after. Bring it back with `kurono.vfcopyfix=0`.
</details>

<details>
<summary><b>Two clocks in one machine</b> · a timeout that had already passed</summary>

Each core has its own time counter, and Kurono read them as if they were one. On the laptop, firmware had left them 0.6 to 0.9 seconds apart. A screen update a few milliseconds old was reported as 250 ms late, because the start was read on one core and the end on another.

It only ever showed on real hardware. Kurono now clears the offset on every core at boot. Bring it back with `kurono.tscadjust=0`.
</details>

<details>
<summary><b>The log that locked itself</b> · silence at 20 cores</summary>

The log held its lock while writing to the file system. The file system, holding its own lock, sometimes printed a line to the log. With 20 cores those two met head on, and the machine went quiet without a last message, because the log was what had stopped.

The log's lock now covers only a small buffer, and nothing else is taken under it. Freezes went from 5 in 94 boots to 0 in 94. Bring it back with `kurono.rtlogleaf=0`.
</details>

## Run it

### On a PC

One stick holds the live system and the installer. Build it, write it to a USB stick of 4 GB or more, and start the PC from it in UEFI mode, with Secure Boot off:

```bash
cd src && KURONO_KERNEL_BASE=0x14000000 make -j$(nproc) usbimg USB_SETUP=1 USB_KFS_MB=1536
sudo dd if=../build/kurono-usb.img of=/dev/sdX bs=4M status=progress conv=fsync
```

Check `/dev/sdX` with `lsblk` first, because everything on that drive is replaced.

The first page asks whether to install Kurono or try it. **Try live mode** opens the desktop right there. Files are saved on the stick, and every write to a drive inside the PC is refused. **Install Kurono** restarts into the setup, which uses free space next to Windows or Linux and leaves their partitions alone. If there is no free space, it says so and changes nothing. Make a backup first anyway.

Read [Boot on hardware](docs/beginners/boot-on-hardware.md) before you start.

### In a window

To look around first, QEMU will do. Drawing is slower there than on a real machine.

```bash
qemu-system-x86_64 -enable-kvm -cpu host -smp 8 -m 8G -boot d \
  -cdrom build/kurono.iso -vga std -serial file:kurono.log \
  -device e1000,netdev=n0 -netdev user,id=n0
```

The system log goes to the serial port, here `kurono.log`. After a crash, `kos crash` prints the last panic with its stack. The record survives a reboot.

| Add to the boot line | What happens |
| --- | --- |
| `kurono.autologin=1` | skips the sign-in screen |
| `kurono.gui.run="@firefox"` | opens Firefox once the desktop is up |
| `kurono.themetour=all` | walks through the themes, as in the recording above |
| `kurono.devtest=1` | tests the shell, the compiler, the Linux guest and screenshots |
| `kurono.lockcheck=1` | checks the lock order while the system runs |

### Build it

On Debian 13:

```bash
sudo apt install build-essential nasm musl-tools gnu-efi grub-efi-amd64-bin xorriso mtools dosfstools gdisk python3
cd src && KURONO_NO_KLD=1 KURONO_KERNEL_BASE=0x14000000 make -j$(nproc) iso gpu-efi
```

`KURONO_NO_KLD=1` leaves the Linux drivers out. That is enough for QEMU. For Wi-Fi, a touchpad or a webcam on a real machine, build their containers first and leave the switch away. The first script fetches the Linux source they are made from:

```bash
cd kld && bash tools/fetch_linux.sh
make driver=iwlwifi      # one for each driver, the names are in kld/families
```

You get `build/kurono.iso` for a USB stick or QEMU, and the UEFI loaders in `build/boot/`. Always set `KURONO_KERNEL_BASE`. Without it the kernel sits at a low address that Claude Code and the static tools need for themselves.

### Test it

```bash
tools/ktest/ktest all -k "$PWD"
```

Each test starts from a frozen, already booted QEMU machine, so it does not pay for a boot. The recordings on this page were made with the same tool. The tests go from caps lock to Firefox playing a video. It needs a prepared disk image, described in [tools/ktest](tools/ktest/README.md).

## What is missing

- Two laptops are the only real machines so far, both with Intel processors. AMD hardware has not been tried.
- Wi-Fi networks that offer only WPA3 cannot be joined yet. WPA2, and WPA2 and WPA3 mixed, are fine.
- Firefox runs without its sandbox.
- The laptop's battery level cannot be read yet.
- The drivers for NVIDIA cards and for Intel's 3D engine have only met simulated cards.
- Installs from before December 2026 still keep files in KFS, an older stopgap that holds them in memory and saves every 30 seconds. Settings > Storage moves them to ext4.

[STATUS.md](STATUS.md) says what was tried where.

## Where next

| If you want to | Go to |
| --- | --- |
| know what works today | [What is Kurono](docs/beginners/what-is-kurono.md) |
| put it on a real machine | [Boot on hardware](docs/beginners/boot-on-hardware.md) |
| look around first | [Try it in a VM](docs/beginners/try-in-a-vm.md) |
| read the kernel | [Architecture](docs/developers/architecture.md), then [`src/kernel`](src/kernel) and [`src/proc`](src/proc) |
| see how Linux programs run | [`src/linux`](src/linux) and the [lock order](src/linux/LOCK_ORDER.md) |
| add a hardware driver | [KLD](kld/README.md) and [`kld/`](kld) |
| write an app | [The kui toolkit](docs/developers/kui.md) |
| look up a boot flag | [Boot flags](docs/developers/boot-flags.md) |
| rescue a broken disk | [Recovery toolbox](docs/recovery.md), 23 tools for Windows, Linux and FAT disks |
| know what is coming | [Roadmap](docs/roadmap.md) |

## AI usage disclosure

From now on, we will disclose anything AI-related in Kurono OS. We use it for debugging, patching small code, and stress testing various components of the OS.

Testing is the main reason. Kurono is a single-developer project, and we don't have the time to run as many tests as an AI can run in parallel. It helps us find bugs that only a few users would ever run into. We would rather use it and fix those than abandon the people who hit them and only care about the most common setups.

We aim to only use AI where it's needed, and not because we are too lazy to do something ourselves. Later on we may also use it for specific components, such as drivers for a specific set of hardware, but not to replace human code or work.

We will put disclaimers where LLM tools coded something, so you can see the code directly and choose whether to use it or not.

It is true that others succeed without the help of an LLM, but in a project this big we plan to use it responsibly, as a tool and not as a way to skip work.

We apologize for any inconvenience caused to users by past negligence.

## Licenses

Bundled software keeps its own license. ntfs-3g, e2fsprogs, dosfstools, TestDisk, chntpw and parts of lwext4 are GPL, FFmpeg is LGPL and BearSSL is MIT. The driver containers are built from Linux source, which is GPL-2.0.
