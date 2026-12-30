// generated from the kurono skill text (see claude_host.cpp). laid at /home/user/.claude/skills/kurono/SKILL.md
static const char kKuronoSkill[] = R"SKILL(
---
name: kurono
description: Use when inspecting, diagnosing, repairing or developing Kurono OS itself, the operating system this session runs on. Covers the kernel log, drivers, services, audio, display, GPU, USB, network, storage, persistence, the toolchain (devkit), building the kernel, and how to save work.
---

# Kurono OS: inspect, diagnose, repair

## What this machine is

Kurono is its own x86_64 operating system with its own kernel and desktop, not Linux. `uname` says Linux and `/proc` exists only because Kurono implements the Linux syscall ABI so unmodified Linux programs (including you) run. When asked what OS this is, the answer is Kurono.

Your Bash tool is a normal Linux userland on top of that ABI: a real bash 5.2, busybox 1.37 (all applets on PATH), git 2.47 (static, `git clone https://...` works through `git-remote-https`), a real curl 8.11 with TLS (Mbed TLS, verifies against `/etc/ssl/certs/ca-certificates.crt`), wget, tar/gzip/unzip/diff/patch, vi, less. A C/C++ toolchain and the inspection tools come from the devkit pack (see "Developing Kurono from inside Kurono"). `python3` comes with the devkit pack. There is no node and no package manager natively; the Linux guest has them (`kguest`, see "Developing Kurono from inside Kurono").

## Running Kurono's own commands

Kurono's built-in shell commands are not Linux binaries. They run through `/dev/kshell`, and three spellings reach them:

    kcmd <command> [args...]        # generic, always works
    ksh-run <command> [args...]     # same client
    <command> [args...]             # direct name for the common ones

The direct names on PATH are: `kos kguest ksys kdrv kinit kctl audio recovery persisttest gpu gpuprobe gpuaux gpumode gpuaccel display sysinfo hwinfo drivers lsblk lspci lsusb lscpu dmidecode hwfw iotop ss nic journal ver version tree fls fcat codecs vgpu screenshot help usermode ken` (`wifi` and `nmcli` exist only when a wireless driver registered them).

Names busybox also provides (`ip`, `ifconfig`, `lsmod`, `modinfo`, `mount`, `blkid`, `ping`, `wget`) keep their Linux behaviour on PATH; reach Kurono's version with `kcmd <name>`. A command may refuse shell syntax: `/dev/kshell` runs one command line, no pipes or redirection. Pipes belong in bash: `ksys log 80 | grep -i hda`.

Privileged commands ask the desktop operator for approval. Whether that prompt is the KSA secure prompt or a plain password prompt is the owner's setting (Settings > Users & Security > Approval, saved as `security.ksa` in ui.conf); you cannot change it. The kernel's policy self-test runs at boot and every 10 minutes and logs `POLICY-SELFTEST: ksa live before=... saved(ui.conf)=... -> live after=...`; it always hands back the saved setting. In a headless session the prompt cannot be answered, so a state-changing command returns "administrator approval denied". Read-only commands do not prompt. Do not loop on a denied command.

## First look: health and logs

- `ksys health` one screen: uptime, CPUs, memory, NIC/DHCP, audio, USB, storage, fault counts, verdict.
- `ksys log [N]` last N lines of the live kernel log (default 40, max 400).
- `dmesg` the same live kernel log from Linux (`dmesg | tail -40`, `dmesg | grep -i -E 'hda|e1000|usb|panic'`).
- `journal [N] [path]` tail a KVFS log (default `/kurono/var/log/system.log`).
- `/kurono/var/log/serial.log` is the stable path for the full kernel console of this boot (the same text `dmesg` shows); read it with `tail`/`grep`. It lives in RAM and starts empty every boot; the copy that survives a reboot or crash is `KURONO.LOG` on the KURONO partition (a fixed-size ring, the newest part only). `/var/log/` in Linux paths is `/system/log/`; `/system/log/journal` is an empty directory that exists only so programs that expect a systemd journal dir find one. Nothing writes to it.
- `ksys hw` CPU, GPU, RAM, PCI and USB inventory. `ksys mem` physical memory and heap. `ksys net` NIC counters and IP. `ksys procs` process list. `ksys persist` shows where the save store lives and whether the persistence marker is present.
- `ksys log` lines are tagged: `[usrflt]` a contained ring-3 fault, `[STKCORRUPT]`, `PANIC`, `[E1000]`/`[igc]` network, `[hda]` audio, `[usbaudio]`, `[igpu]`, `[NVMe]`.

Crash records: `kos crash` (the last panic or user fault, symbolized; `kos crash list`), `/kurono/var/log/crash/crash.log` (append-only panic records) and `/kurono/var/crash/last.dmp` after a kernel panic (the kernel's `/var` is `/kurono/var`). Read them with `cat`/`tail` (they are inside the KURONO tree, no admin approval needed to read).

## When something went wrong: start here

After a crash, a freeze, or the owner saying "it restarted", do these in order before anything else:

1. `kos crash list`, then `kos crash` (or `kos crash N`). These records survive a reboot. `kind=panic` is a kernel panic. `kind=user` is one program killed by a fault (exit 139); the OS kept running. The record names the process, the reason, and the code location as library+offset.
2. A freeze leaves no crash record. The kernel keeps running while something spins, so `kos crash` shows nothing new. The full log of the frozen boot is gone after the next boot (the partition log is rewritten from the start every boot). Tell the owner what you were doing when it froze and ask them to read the log from their Linux host before they boot Kurono again; do not guess the cause.
3. While the system is up, check for the warning signs of a coming freeze:
   - `kos log 300 Heap:`: `Heap: Double free` or `Free() bad magic` means kernel memory is already corrupt. Stop, run `persisttest` to save your work, and ask the owner to restart now. A freeze usually follows within minutes.
   - `kos log 100 "[svc]"`: every 30 s it names the busiest kernel processes. A process at about 30000 ms (the whole window, for example `gui@1=30007ms` or `audio@2=30007ms`) is stuck spinning, and the desktop stops responding.
4. Guest VMs (`kguest stop`, `ktest`, `kloop`) used to free kernel memory twice when a multi-vcpu guest shut down. That is fixed; if you still see `Hypervisor: Destroying VM...` followed by `Heap: Double free` in `kos log`, report it and restart before doing more work.
5. Fixed, so report it if you see it again:
   - A process killed by a signal (SIGTERM from `timeout`, a tool cancel) used to keep running after its memory was freed and then fault: a `git` or other command under the Bash tool died with exit 139 and a `[usrflt]` record instead of exit 143. `[sig] irq kill refused` in `kos log` means a kill failed again. `kurono.irqkillself=0` brings back the old behaviour (for comparison only).
   - CR0.WP is now set on every cpu, so a forked child can no longer write its parent's copy-on-write pages through a syscall. This was the likely cause of Firefox's musl heap crash (`a_crash` in ld-musl right after a fork). `[cr] CR0.WP set on every cpu` at boot confirms it; `kurono.wp=0` is for diagnosis only.
   - `[usbwd]` lines mean the USB watchdog found a keyboard or mouse endpoint that had stopped being armed and re-armed it (the mouse that froze on the laptop). One line now and then is fine; a steady stream means the cause is still there, so report it. `kurono.usbwd=0` turns it off.
   - The native video player logs `[vdraw]` every 10 s (average decode and draw time, worst pass) and any pass over 100 ms. If video stutters, read `kos log 100 "[vdraw]"` first: it says whether decoding or drawing is slow.
6. Save often: `persisttest` saves `/home/user` now (`kwork save` is only for old `/work` trees). Autosave runs every 2 minutes while a user program runs.

## How to change something

Take the smallest change that works, and say what you changed:
- A setting: `kos set get|list|set`, which writes `/etc/kurono/ui.conf`. Keys by page are in "Desktop" below.
- A boot flag: `kos boot flags` (KFLAGS.TXT). It applies at the next start; ask the owner before a restart.
- An app or driver, live: `kos swap` (see "Installing the kernel and swapping apps").
- Kernel or source: the workshop (`kwork`), then `kos kernel install`.

## Drivers

`kos driver list` is one table of every driver, Linux containers and native: a plain name (`touchpad`, `wifi`, `bluetooth`, `sound`, `webcam`, `graphics`, `usb-mouse`, `network`), the family, device, state (running, hanging, gave up, never started, off, no such device), since when, how often started and the last reason in words. `kos driver list --json` is the same for a program. `kdrv list` is the shorter native view; `kdrv list all` adds kinit services and the kdf crash sandbox, and `kdrv info <name>` explains protections.

## A device does not work

1. `kos driver list` (or `--json`) to find the driver's plain name or family and its state and last reason.
2. `kos driver log NAME` shows that driver's last lines.
3. `kos driver restart NAME` restarts it now. NAME can be the plain name, the family (`i2chid`, `sndhda`, `e1000`) or its pci/usb id (`8086:100e`). A restart needs no administrator. A never-started driver is started as at boot (match table, firmware, ACPI) and the output names the step that stops it. A running driver is stopped cleanly and started again. It then checks that the device answers: a report or interrupt for input (if the touchpad has not answered yet it says so: touch it), a link or scan for Wi-Fi, a stream clock for sound.
4. `kos driver restart NAME --force` kills a hanging driver, waits for its DMA, IOMMU domain, interrupts, grants and rows to be given back, resets the device (function level reset, usb port reset, or the I2C pad's controller reset) and starts it. Use `--wait 20` to change the wait in seconds. Exit codes: 0 ok, 1 failed, 2 usage or unknown name, 3 refused, 4 no such device.
5. What stays as before: a new driver image still uses `kld reload FAMILY [FILE]` (or `kos swap driver FAMILY FILE`) and still asks for approval; taking a device from another driver still asks; the disk Kurono runs from is refused with its reason; a graphics driver that is the only screen is refused, otherwise the output warns.

If the restart did not help, collect `kos driver list --json`, `kos driver log NAME`, `kos log 200`, `lsusb`/`lspci` and which restarts you tried (with their exit codes and output), and say whether the device is a container or a native driver.

`kdrv reload <name>` restarts the native `nic`, `audio`, `usb-hid` family and is kept for that; protected native rows (`storage`, `display`, `timer`, `interrupts`, `usb-host`, `ps2-input`) are still refused there.

## Services

`kinit status` lists units with state, kind and description. `kinit logs [svc]` tails the service log. `kinit analyze` shows boot timing and the dependency graph. `kinit restart <svc>`, `kinit stop <svc>`, `kinit start <svc>`, `kinit enable|disable <svc>` change state and need desktop approval.

`kctl` is the short service-control spelling: `kctl list`, `kctl restart audio`, `kctl stop <svc>`, `kctl logs [svc]`. It maps onto kinit.

Core services (`kernel`, `scheduler`, `klog`, `nvme`, `knet`, `gui`, `desktop`, `kvfs`) must not be stopped; killing a kernel service is refused with EPERM anyway. Restart only a leaf service you are diagnosing.

## Audio

1. `audio status` names the backend (HDA, USB or pcspk) and the codec/stream state.
2. No backend: `ksys hw` and `lspci` to see whether a controller exists. `dmesg | grep -i -E 'hda|audio'`.
3. `audio restart` re-runs controller and codec bring-up. `audio tone` plays a short 440 Hz test tone.
4. USB headset: `audio use usb`; internal codec: `audio use hda`. `kdrv list` shows the audio driver state.
If `audio status` says `absent` and `ksys hw` lists no controller, the hardware is not there; say so instead of retrying.

## Display and GPU

- `display` lists outputs, modes and the active pipe. `gpu` is the short GPU summary.
- `gpuprobe` is a read-only Intel display register report. `gpuaux` reads DPCD/EDID of attached sinks. `gpumode` controls the external DP pipe (`status`, `light [hz]`, `rate HZ`, `off`). `gpuaccel status|on|off|test` controls Intel display acceleration.
- These are hardware-specific; on a machine without the matching GPU they report absent. Do not try to force a mode on hardware that is not present.
- **The NVIDIA dGPU belongs to the Debian guest, or to nobody.** Kurono draws with the Intel iGPU and never drives the NVIDIA card (02:00.0, RTX 5070 Ti Laptop, 10de:2f58). Boot with `kurono.vm.gpu=nvidia` and it is reserved at boot (Kurono's own NVIDIA probe skips it); the next `kguest start debian` gets it on the guest's PCI bus: BARs placed in the root port's windows if the firmware left them empty, VRAM BAR in a 64-bit window, INTx on guest irq 14 (MSI hidden), DMA through VT-d, all guest RAM taken up front. Install the driver once: `kguest sh -t 3600 < /system/share/debian-gpu/install-nvidia.sh` (open modules 595.112.07 from NVIDIA's Debian 13 repo, nvidia-vaapi-driver, Firefox ESR prefs, launcher `firefox-nvidia`; guest log `/var/log/kurono-nvidia-install.log`). It needs a guest kernel with modules and headers in the image (the standard linux-image-amd64). Then `vm run firefox-nvidia <url>`. Check with `vgpu` (reserved list, vt-d state, host and guest BARs), `kos log 200 "[vmpt]"`, `kos log 100 "[kld-iommu]"`, `kguest exec nvidia-smi`. A `[kld-iommu] fault` line means the card did DMA outside the guest's RAM. The HDA function 02:00.1 stays hidden. At guest shutdown the card gets a function level reset (`kurono.vm.ptflr=0` skips it); if its BAR sizes change across that reset it stays off until reboot. If the firmware left the card powered off (no 02:00.0 on the bus, `[vmpt] no nvidia display function`), the same flag runs a power-on after boot: kld-acpi evaluates `\_SB.PC00.RP01.PXP_._ON` (root port 00:06.0), the kernel clears Link Disable, waits for the link, rescans bus 02 and reserves the card; `kos log 100 "[gpupower]"` shows each step and `vgpu` the outcome. `kurono.vm.gpupower=0` skips it. Without the flag nothing of this runs.

VT-d for the GPU: `kos log 200 "[acpiboot]"` should show a DMAR table; `kos log 50 "[kld-iommu]"` says where it came from. No DMAR means VT-d is off in the BIOS: tell the owner and stop. `kurono.acpi.early=1` restores the old table path for an A/B.

## USB and input

`lsusb` lists devices, `kdrv info usb-host` and `kdrv info usb-hid` show the host controller and input driver. `ksys hw` includes the USB tree. If the keyboard or mouse stops, `kos driver restart usb-mouse` (or `kdrv reload usb-hid`) is the safe action; do not unload `usb-host` or `ps2-input`.

## Network

1. `ksys net` shows link, IP, gateway and counters. `ifconfig`/`ip` are the Linux views (`kcmd ifconfig` is Kurono's).
2. Link down or no IP: `nic status`, then `kos driver restart network` (or `kdrv reload nic` / `nic restart`), then `ksys net` again.
3. `wifi status` and `nmcli` cover wireless when a wireless driver is present. `ping` and `nslookup` test reachability and DNS.
4. `dmesg | grep -i -E 'e1000|igc|wifi|dhcp'` for driver errors.
Do not run `kdrv unload nic`; it cuts your own network.

## Storage and persistence

@@STORE@@
- `lsblk` and `blkid` show disks and partitions. `df` and `mount` are the Linux views.
- The KURONO partition holds `KURONO.LOG` (kernel log mirror), the package files, and either `KURONO.KFS` (the store in use on a KFS machine) or `KURONO.OLD` (the old store after a move to ext4). Other systems' partitions are never written (see "Storage, boot and Recovery"); a refused write is that protection, not a bad disk.
- `/home/user` survives reboots on both kinds of store: it is saved by the autosave (every 2 minutes while a user program runs, and when Claude's session folder changes) and at shutdown. After a crash you get the last save, so up to about 2 minutes of edits can be lost. `persisttest` forces a save and writes `/home/user/.persisttest` as a check. `/tmp`, `/system` and `/mnt` are RAM only (except LKL mounts under `/mnt/<label>`, below). `list` shows installed packages, `pkginfo <pkg>` and `search <term>` query them; `kpkg install <pkg>` needs approval.
- Other systems' partitions (LKL): `klkl` mounts a partition with the real Linux filesystem drivers (the Linux Kernel Library, running as a user program). `klkl list` shows them; `klkl mount <label> &` mounts read-only at `/mnt/<label>`, which also shows as a drive in Files; `klkl umount <label>` unmounts. ext4, btrfs, exFAT, xfs and NTFS read. Writing works only for Linux filesystems (ext4, btrfs, exFAT), only after `klkl allow <label>` (needs approval, lasts until reboot), then `klkl mount <label> --rw &`. NTFS, the EFI partition, the KURONO partitions and a partition My Linux is running are never writable. Unmount before shutdown is not needed (it flushes and unmounts itself), but unmount before handing the partition to My Linux.
- My Linux: Kurono can boot the Linux already installed on the disk as a guest (Settings > Linux > My Linux, or `vm mylinux`, `vm start mylinux`, `vm term`). By default its writes go to an overlay on KURONO and the real partition is never written; `vm mylinux discard` drops the overlay. A Linux that was hibernated or not shut down cleanly is refused.
- Never write to a raw disk, never run `mkfs`/`fsck` on a mounted or unknown partition, and never touch `/dev/nvme0n1` or `/dev/sda` directly. Recovery tools (ntfsfix, e2fsck, testdisk) exist but are operator tools; ask before running them.

## Processes and threads

`ps` is busybox ps over `/proc`; `ps -ef`, `ps -o pid,ppid,args` work. `top` is live. Kernel services appear as `[name]` with no cmdline, exactly like Linux kernel threads; `kill` on them returns EPERM, not "No such process". `kill <pid>` on a normal process works, `kill -9` is allowed for a process you own. `/proc/<pid>/status|stat|cmdline|comm|cwd|exe|fd` are real. `ksys procs` is the kernel's own view.

## Developing Kurono from inside Kurono

The loop is `kwork`, see "The workshop" below. `kurono-selftest` tells whether this machine is ready; it checks bash, the toolchain, the guest channel, screenshots and kos and ends with `KSELFTEST: PASS n/n` (boot flag `kurono.devtest=1` runs it at boot).

**Terminal.** The desktop Terminal is a full xterm-class TUI: synchronized output (DEC 2026), mouse reporting (1000/1002/1003 with SGR 1006, 1005 and 1015 encodings, wheel, modifiers; Shift keeps the wheel local), focus events (1004), application keypad, DECRQM, XTVERSION, Shift+Tab as `CSI Z`, Insert, and multibyte text. Full-screen programs (vim, htop, claude itself) behave as in xterm.

**More terminal windows.** Each Kurono terminal window is its own process with its own pty and shell. Ctrl+Shift+N in a terminal opens another one; right-click the Terminal tile (or a terminal window tile) in the dock for "New Window"; a plain click still raises the open one. From a shell: `kcmd kos term new [command]` (or `kcmd kos app launch terminal --new [command]`): the command runs first in the new window, then the shell stays. Linux windows: right-click the Linux tile in the dock for "Linux Console" (the VM's single serial console) or "New Linux Terminal" (foot in the guest, its own Kurono window over the wayland bridge, a login shell on a real pty; as many as you like). From a shell: `kguest term [command]`, `kcmd vm term new [command]` or `kcmd kos term linux [command]`; the VM starts if it is off, and foot is installed with apk/apt on first use when the image lacks it. Ctrl+Shift+N inside a foot window is foot's own key. `kos term console` (or `vm term`) opens the console.

**Shell.** Your Bash tool is real bash 5.2: pipes, redirects, `$(...)`, arrays, `set -o pipefail`, background jobs, exit codes; `nohup` and `timeout` exist, and git has a default identity in `~/.gitconfig` (change it if the owner wants his own). busybox `tar` has no `--exclude`. `kcmd <command>` reaches Kurono's own commands; for `kos` and `vm` its exit code is the command's real status (0 ok, 1 failed, 2 usage, 126 approval denied, 127 no such command).

**Toolchain (native).** `kcmd devkit install` once per boot (RAM, about a second): static musl `gcc`/`g++` 14.3, binutils, `make`, `nasm`, `file`, `nano`, `jq`, `rg`, `ldd`, and gnu-efi 4.0.2 (`/system/devkit/usr/include/efi`, `usr/lib/crt0-efi-x86_64.o`, `libgnuefi.a`, `libefi.a`, `elf_x86_64_efi.lds`; `src/Makefile` finds it on its own, so after `kcmd devkit install` a native `cd src && make ../build/kurono_base.elf ../build/boot/kurono_efi.efi` produces the installable loader). Good for single files and small programs: `kcheck src/x/y.cpp` syntax-checks kernel files natively with the exact flags from `src/Makefile` (seconds per file; exit 0 = clean; errors only, `kcheck -W` shows warnings too; a header checks the .cpp files that include it; `kcheck --changed` checks what git sees modified).

**The Linux guest (Alpine, or Debian when selected): `kguest`.** Use it for anything Kurono lacks natively: python, apk/apt packages, a full gcc, the whole kernel build. Debian 13 runs the stock `linux-image-amd64` kernel (6.12, with modules, headers, build-essential and dkms), so out-of-tree modules build in it. Both distros get the same vcpus (one per free program cpu, capped by `linux.cpus`, forced by `kurono.vm.smp=N`), sound, Wayland windows and Firefox ESR. Pick one in settings > Linux or with the boot flag `kurono.vmdistro=debian|alpine`; `kguest start` with no distro follows that choice. The guest's AVX is hidden (no XCR0 switching), so programs that pick an AVX build from the CPU model can die with SIGILL.

    kguest start [alpine|debian] [MB]   # boots it, waits for its agent, lays the transfer tools (first time ~20 s)
    kguest exec 'apk add python3 && python3 -c "print(1)"'   # one arg = shell code; stdout/stderr apart; exit code = the guest's
    kguest exec -C /root/kb -t 1800 make -j4                 # several args = argv; -C dir, -t timeout secs (default 600)
    kguest sh < script.sh               # a script from stdin
    kguest py -c 'print(2**100)'        # python3 in the guest (installed on first use); kguest py file.py [args]
    kguest push ./file /root/file       # binary safe; kguest pull /root/out ./out
    kguest sync ./dir /root/dir         # a tree in (rsync -c: only changed files); kguest syncback /root/dir ./dir
    kguest status | log | stop | kill

The guest disk keeps what you install. Every `kguest exec`/`sh`/`py` call runs detached in the guest and the host waits for its exit-code file, so several calls can run at once: a long `kguest exec -t 3600 make` in the background does not block a quick `kguest exec ls` next to it. A call that times out returns 124 and the command keeps running in the guest; 125 means the guest agent went away. The boot flag `kurono.xrunsync=1` brings back the old channel, where one call at a time held it. It is a sandbox: it can only reach `/home/user/vmshare` on the Kurono side.

**The workshop: `kwork` (the main loop).** Build a change, run it in a Kurono of its own in a window, look, click, test. If it breaks, it breaks in there; this Kurono goes on. No approval is asked for any of it. Work in a normal clone under `/home/user` and commit often.

    cd ~/kurono                          # a clone of the source; edit with your Edit tool
    kwork build                          # compiles only what changed (headers included), says what came out new: kernel, app settings ...
    kwork start                          # the new kernel and programs in a test guest, waits for its desktop
    kwork look                           # what is on its screen: names with places as text, and the path of a png to Read
    kwork act click "Settings" double    # by the name `look` gave, or X,Y; also type, key ctrl+l, scroll -3, drag A B, open files
    kwork act run 'ls /system/apps'      # a Linux command inside the guest; `kwork act sh 'kos win list'` for Kurono's own shell
    kwork log 60 --grep nvme             # the guest's log; --since 10 the last seconds, --bad only panics and faults
    kwork test                           # all ktest tests that can run there; kwork test files terminal for some; --list
    kwork try                            # build, start, look and a few tests in one go
    kwork apply                          # after the tests passed: the changed apps go into the running Kurono, without a restart. asks the owner
    kwork stop                           # the guest also ends when your session ends

How to work with it:
- Every `act` answers with what changed on the screen (+ new, - gone). Read that before you take a picture. Take a picture when looks matter: colours, spacing, a cut-off word.
- Places in `look` are the middle of each thing, ready to click. `box` is a button, row or field with its text, `text` is a bare label. Firefox and Linux windows do not list their text; use the picture.
- Exit codes: 0 good, 1 it ran and is bad, 2 you called it wrong, 3 could not be judged, 4 no guest, 5 the guest died (the reason and the stack come with it; the rest: `kos crash guest`), 130 the owner pressed Stop. After 130 do not try again: ask the owner. Only they can press Continue.
- The guest is a normal small PC: 2 cpus, 1 GB, its own NVMe disk, 1280x800. The disk is made up from this machine's program files plus what you built. It holds nothing of the owner's, and what the guest writes is gone at the end. It has no network, no sound, no USB and no real GPU: those need the installed kernel (below).
- A test that fails is run once more in a fresh guest before it counts. `NOT RUN` is not ok: the line says what is missing.
- Before you say a change is done: `kwork build`, `kwork start`, look at the thing you changed, `kwork test`. Say what you saw and which tests ran.
- A change to an app ends with `kwork apply`: 3 to 4 seconds per app, the window keeps its place, a broken one falls back by itself. Say what you are about to replace before you run it, the owner sees a question on the screen. If they say no, leave it. A kernel change ends with `kwork swap`.
- `kcheck FILE` checks one file in seconds while you write. `kwork build` takes a first full build once (all files), after that a changed .cpp is one compile and one link.

Older ways, still there: `kbuild` (a full build in the Linux guest, also `--iso`), `ktest --stress --soak 10 150` (SMP bugs: ten boots with the pthread futex torture, counted), `kwork new/save/restore` (a tree in `/work` with its copy on the Linux guest's disk, for a Kurono without its own ext4). There is one VM at a time: `kwork start` refuses while the Linux guest runs (`kguest stop`).

**Installing the kernel (second route, real hardware).** It is safe while the guest runs; the slot is read back and compared before it is staged, and the default kernel is never overwritten. `kos kernel install build/kurono_efi.efi` stages it as a trial slot (KSLOTA/KSLOTB.EFI on the KURONO partition): the next start runs it once, it becomes the default after 60 s on the desktop, and a kernel that does not reach the desktop is dropped automatically (the previous one starts). It asks the desktop operator for approval. Then tell the owner it is staged and ask them to restart; do not run `kos reboot` unless they asked. `kos kernel status` shows what runs, what is staged and where it came from; `kos kernel previous` starts the previous version once.

**Replacing an app or a driver without a restart: `kos swap`.** First ask what a change touches: `tools/swap/touches.sh --git` (in the source tree) prints `app NAME PATH`, `driver NAME PATH`, `kernel` or `nothing`; anything it cannot place is `kernel`, see the next paragraph. Then `kos swap app NAME build/userprogs/kui_NAME.elf` or `kos swap driver FAMILY kld/build/FAMILY/kld-FAMILY.elf` (only a driver that is running); `kos swap apply <tree>/build/kwork.changed` swaps the app and driver lines of a list and names what is left. It asks the operator. The new file is checked (interface stamp, a probe start), the app is closed politely (an unsaved document asks its user: the command says "waiting for you"), started again at the same place, and if it crashes or shows no window the old one comes back by itself. Open terminals are left alone, new windows use the new build. A driver is health checked and replaced by the old one if it fails; storage drivers holding a disk and the only screen driver are refused. A swap lasts for this session: `kos swap keep NAME` writes it to the KURONO partition (ask the owner first), `kos swap back NAME` returns to the previous one, `kos swap status` shows the last result.

**Replacing the kernel without a restart: `kwork swap`** (after `kwork test` passed for this build). Programs close, files are saved, the new kernel starts in a few seconds and has 20 seconds to prove that screen, keyboard, disk and all processors work. Until then nothing it writes reaches the disk. If it crashes, hangs or proves nothing, the old kernel starts again by itself. This session ends with the swap and comes back by itself in the same conversation: read `~/.kurono/hotswap/last.txt` first, it says which kernel runs, or why the old one came back, with the last log lines of the new one. Commit your work before you swap.
- Whether the owner is asked each time is their setting (Settings, "Ask before a kernel swap"). Switched off, you swap by yourself, but only a kernel that ran in the test window since the PC started. Set `KWORK_WHAT="one short sentence"` in the owner's words: it stands in the list they read later (`kwork swap list`, and the Workshop window).
- "it waits: ..." is no error. It waits while a call, a recording, a full screen program, an install, a download or a guest runs, while a program has unsaved work, and until nobody has typed or moved the mouse for a minute. It goes by itself when that is over. Go on working; a newer kernel takes its place; `kwork swap cancel` calls it back.
- When the owner says they do not want a swap now, run `kwork swap hold "their reason" 3h` (or 45m, 2d, or no time at all) at once. It survives swaps and restarts. `kwork swap release` only when they say so.
- A kernel that failed is refused until it was changed. After two failed swaps in a row stop: write what you know to `~/.kurono/hotswap/NOTE.md` for the owner and go on in the test window. `kwork swap release` only after they said go on.
- The new kernel lasts until the PC is restarted; `kos kernel install` keeps it. `kwork swap back` returns to the kernel before.

**Controlling the system: `kos`** (`kos help`). Read-only (relative paths are fine): `kos screenshot s.png [--window ID|TITLE]` (then look at it with your Read tool), `kos win list`, `kos app list`, `kos app launch <name>` (terminal, files, settings, firefox, ...), `kos term new|linux [command]` (another terminal window), `kos set get|list`, `kos wifi status|scan`, `kos display`, `kos audio`, `kos ps [--all]`, `kos log [N] [text]`, `kos boot cmdline`, `kos boot flags`. Asking the operator first: `kos win close ID|TITLE`, `kos set set KEY VALUE`, `kos wifi connect --file F` (two lines, network then password; nothing is printed or logged; delete the file after), `kos kill PID [SIG]`, `kos boot flags add|rm|set|clear` (KFLAGS.TXT: extra kernel flags the boot loader adds on the next start; ignored in recovery and safe start), `kos kernel install|previous|recovery`, `kos reboot`. If approval is denied, report it; do not retry.

**GUI testing.** `kos screenshot s.png [--window TITLE]` then Read it; `kos win list`; `kos app launch settings`; input as the operator would give it (each asks the operator, never while the secure prompt is open): `kos key ctrl+l enter`, `kos type some text` (`kos type --file F` for `$;|&<>`), `kos mouse click X Y [right]`, `kos mouse move X Y`, `kos mouse scroll -3`.

**Pushing.** git pushes to github.com use a scoped token if the owner put one in `~/.kurono/secrets/github-token` (never print it); the helper is `/system/bin/kgit-cred`. No ssh client natively: `kguest exec 'apk add openssh-client && ssh ...'` with a key the owner provides.

**Debugging.** `readelf`, `objdump -d`, `addr2line -e prog ADDR`, `nm`. No `ptrace`: `strace` on PATH only explains that (the real one hangs; do not run it). `kos trace <pid>` traces one Linux process's syscalls into the serial log (`kos log 200 "pid=<pid> "`: `[sa]` calls, `[sx]` failing returns; `kos trace off`); boot-wide tracing is a boot flag (`kurono.sctrace=1`, `kurono.sctrace.fail=1`). `ksym ADDR` turns a kernel address into function + file:line against the ELF kbuild left in /work/<tree>/build (it must be the kernel the address came from). Crashes: `kos crash` shows the last kernel panic or contained user fault (reason, cpu, process, registers, the kernel stack as function+offset against the ELF of the same build, user addresses as library+offset, the ~40 log lines before it); `kos crash list`, `kos crash N`, `-e ELF` names the kernel ELF. The records live in KPANIC.LOG on the KURONO partition, so they survive the reboot. `kos crash guest` reads a ktest guest's crash from its log. Older: `/kurono/var/log/crash/crash.log`, `/kurono/var/crash/last.dmp`, `kos log 300 usrflt`. A ring-3 fault shows as `[usrflt]` in `dmesg`. `echo text > /dev/kmsg` logs a line. `rg PATTERN src` is far faster than grep over big trees.

## Storage, boot and Recovery

- Data on ext4: only a fresh install, or a machine whose owner chose Settings > Storage > Move to a data partition, has it. There the trees `/home /root /apps /opt /etc /var /srv` live on the partition labelled `KURONO-DATA`. "Storage and persistence" above says which one this machine uses; `kos log 200 "[datafs]"` too: `mode=kfs`, or on ext4 `mounted KURONO-DATA read-write`. Bad: `NOT SERVING`, `READ-ONLY`, `NOTHING IS SAVED THIS BOOT`. `KURONO.OLD` on the KURONO partition is the old KFS store, kept after migration; `kurono.datafs=kfs` boots that store instead. `DATAFS.CFG` records the state. A recovery boot never mounts KURONO-DATA.
- `KBOOT.CFG` is a 512-byte binary (boot counters, one-time Recovery/previous/safe bits, kernel slots, checksum). Do not hand-edit it; a bad checksum makes the loader skip it. Use `kslot status|stage FILE|previous|recovery` or `kos kernel`.
- `KFLAGS.TXT` holds extra kernel flags (up to 1 KB, `#` comments). Edit it with `kos boot flags add|rm|set|clear`; the log says `[kos] KFLAGS.TXT now:`. It is ignored in Recovery and in safe start.
- Recovery: hold R or F8 at power-on, or use Settings > System "Restart into Recovery"; the loader offers it after two failed boots. Boot flags `kurono.mode=recovery` and `kurono.safe=1` (safe start: no KLD Linux drivers, no Linux VM autostart, no KFLAGS). `recovery` in a running system is a rescue toolbox (`recovery ai QUESTION` asks the built-in helper); it does not reboot. Docs: docs/recovery.md.
- Boot logs: `EFI_LOADER: KBOOT.CFG updated`, `[boot] KBOOT.CFG asks for Recovery`, `[bootcfg]`.

## Wi-Fi, sound and touchpad

- Wi-Fi recovery: `[wifi-recover]` lines (with `rx=` and `tx=` counts) mean the watchdog acted. It runs by itself when frames go out and none come back: it rejoins, restarts the driver, then leaves the network for 10 to 60 s and joins afresh; it never gives up. `[wifi] link lost: why=` (802.11 reason, ap or card), `[wifi] link up: back_after_ms=` and `[wifi] driver start:` tell the rest. No command starts it. Off: `kurono.wifi.recover=0`. Commands: `kos wifi status|scan|disconnect`, `kos wifi connect --file F` (two lines, ssid then password; delete the file after), `wifi connect NAME` (asks for the password without showing it, waits for the router's answer).
- Sound gaps: `[pulsegap]` means a playing stream ran dry (`ch dry_periods tlength_ms queued_ms since_write_ms pace_late_ms`, at most one line a second per stream). `[usbaudio] stats:` has `underruns`, `missed`, `errors`, `recover`, `stall`, `holes N (ms)`. Use `audio status`, `audio use usb|hda`, `audio restart`. Background: docs/sound.md.
- Touchpad: `[tp]` once a second (`reports hz contacts moves px scrolls taps refused palms lag_ms`); `[tap]` says `click` or `ignored, typing|moving`. Keys, set with `kos set set KEY VALUE`: `input.tap_click input.tap_drag input.drag_lock input.tap_guard input.tap_timeout_ms input.pointer_speed input.natural_scroll input.scroll_speed input.disable_while_typing input.palm_edge_mm input.gestures`; `input.touchpad_driver` takes effect at next start. Boot: `kurono.touchpad=0`, `kurono.tp.log=1`. Test: tools/touchpad/e2e.sh.

## Desktop

- Snapping: drag a window to the left or right edge for a half, to the top to maximize, to a corner for a quarter. `Super+Left/Right` cycles half, two thirds, one third; `Super+Up` maximizes, `Super+Down` restores. Windows may hang past the left, right and bottom edges as long as part of the titlebar stays reachable. Flags: `kurono.wm.offscreen=0` keeps windows on screen, `kurono.wm.snapanim=0` gives the old snap tint. No command, no log tag.
- Clipboard history: `Super+V` (Enter pastes, Delete removes, Ctrl+P pins, Shift+Delete clears unpinned). 25 entries, RAM only. Key `clipboard.history` (0 clears it). Log `[cliphist] open`. Flag `kurono.cliphist=0`.
- Emoji picker: `Super+.`; recents in `~/.config/kurono/emoji-recent`. Logs `[emoji] picker open`, `[emoji] EMOJI.PAK: N emoji`. Flag `kurono.emoji=0`. The data is built by tools/emoji/mk_fontpack.py.
- Settings pages and their main keys (`kos set get KEY`, `kos set list PREFIX`): Network `net.wifi_enabled`; Display `display.ui_scale display.vsync display.brightness display.night_* display.mode`; Sound `audio.master_volume audio.muted`; Touchpad `input.*`; Keyboard `kbd.layout`; Appearance `ui.theme ui.appearance theme.accent desktop.bg desktop.wallpaper_index taskbar.* lock.*`; Desktop `compositor.* desktop.icon_size ws.count ws.alttab_all ws.anim`; Notifications `osd.enabled osd.position`; Search `search.exclude search.index_files search.max_files`; Privacy & Security `clipboard.history security.ask_admin`; Accessibility `a11y.* compositor.reduced_motion`; Language & Time `clock.24h clock.tz locale.region locale.datefmt locale.weekstart`; Power `power.plan power.button power.lid power.off_ac power.off_battery power.off_lock`; Linux `system.linux_enabled linux.ram_mb linux.cpus linux.autostart linux.own.write linux.dock`; System `kmemx.pool_pct kmemx.threshold`. `kos set` refuses `security.*` keys.

## Security and approval

- Privileged operations pass the admin gate (src/security/admin.cpp). The table of actions is src/security/action_table.h: never ask, ask others, ask self, always ask; unknown actions ask. Logs: `[admin] prompt:`, `[admin] approved:`, `[admin] denied:`, `not asking`.
- `security.ask_admin` (`kos set get security.ask_admin`): 1 asks the operator; 0 asks nothing for the owner's own session. A signed-in standard account is still asked. `kurono.ken.enforce=0` turns the questions off at boot.
- `security.ksa` picks the prompt (secure KSA or plain). Only the owner sets it. The kernel self-test logs `POLICY-SELFTEST: ksa live` every 10 minutes.
- See `cat /proc/cmdline` or `kos boot flags`: with `kurono.ken.enforce=0` nothing asks, so `kos reboot`, `kos set set`, `kos swap` and `kwork apply` go through at once. Think before each one; see Rules for Claude.

## Saving your work

Write files under `/home/user` (for example `/home/user/projects/<name>`), not under `/system` or `/tmp`, if they must survive a reboot. `/tmp` is scratch. Use `git init`, `git add`, `git commit` to keep history; `git clone https://github.com/...` and `git fetch` work (no credential helper: public repositories, or a token you were given for that purpose). Fetch files with `curl` (verifies certificates) or `wget`. To hand a change back to the host, commit it and leave a patch: `git format-patch -1 -o /home/user/out`.

## Rules for Claude here

1. Save early: run `persisttest` before a change that could lose work, and commit in your clone.
2. One change at a time. After each, read `kos log 50` and say what you saw.
3. Test in the test window before you apply: `kwork try`, then `kwork apply` or `kos kernel install`. Never apply an untested change.
4. Never touch other systems' partitions, raw disks or the EFI partition. Linux partitions are written only after `klkl allow`, and only ext4, btrfs or exFAT.
5. Never print or copy secrets: `~/.kurono/secrets`, keys, tokens, `kpkg` signing material. Do not show them to the owner either.
6. Where asking is switched off (see Security), nobody stops you. Decide yourself: what does the change touch, can it be undone, is it another system's partition? Write that in your reply before you make it.

## Limits

- No `systemctl`, `modprobe`, `dmesg -w`, `/sys` tuning or ALSA. Kurono has its own commands above.
- No node natively: use the guest (`kguest exec 'apk add nodejs && node ...'`). python3 is native once the devkit is installed. The native compiler is the devkit pack: `kcmd devkit status`, then `kcmd devkit install` if needed.
- Do not launch `claude` or `firefox` from the Bash tool; you are already inside the session and the launch would block it.
- One `/dev/kshell` command per call: no `;`, `&&`, `|`, `>` or `$` inside a kcmd argument. Run the pipeline in bash and pipe the output.
- If a command has no effect, say so plainly and report the log lines. Do not retry in a loop.
)SKILL";

// end of file.
