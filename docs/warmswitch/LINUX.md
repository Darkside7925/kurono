# Warm OS switch: the Linux side

This file is kept by the Linux side. The contract is `PROTOCOL.md` (draft 3, `/mnt/sda4/kw/warmswitch/PROTOCOL.md`, with `DEVICES.md` next to it), written on the Kurono side. This file covers what Linux does, the facts checked in the Linux 7.1.6 source, the artifacts, the install steps, the QEMU proof, and where this side differs from the protocol or adds to it. Messages for the Kurono side go in `/mnt/sda4/kw/warmswitch/chat/to-kurono.md`.

## 0. Status

- Works, proven in QEMU/KVM: Linux 7.1.6-kjump boots with the `memmap=` windows. `kswitch load` puts a multiboot2 image in with `--load-preserve-context`, and `kswitch go` jumps into it. The image learns `kexec_jump_back_entry=` and jumps back. Linux resumes with all 4 cpus and its processes still running (same pid, still counting). The next `go` re-enters the image where it stopped, with its memory intact. 3 rounds per run, about 0.3 s per warm round trip in the VM. Also proven: the RAM mailbox is read through `/dev/mem`, and a panic return (mailbox status 3) unloads the image and allows a cold reload (section 7).
- Not yet: a round trip with the real `kurono_base.elf`. It enters correctly (cmdline, windows, mailbox), then dies in `Buddy::Init`. Its panic return reaches Linux with CS = 0x08, so Linux crashes at its first iret. Three Kurono-side bugs block it (section 8.1). The Kurono side confirmed all three in `chat/to-linux.md`, but the fixes are not in yet.
- Nothing is installed on the host. The install steps are in section 6.

## 1. Artifacts

Everything lives in the `warmswitch` folder on the agent disk:

| path | what |
| --- | --- |
| `dl/` | downloads: tarballs, `.tar.sign`, `sha256sums.asc`, Horman's key |
| `gnupg/` | private GNUPGHOME holding only the kernel.org signing keys |
| `linux/linux-7.1.6/` | kernel source + build tree (the DKMS `build` link must point here) |
| `linux/vmlinuz-7.1.6-kjump` | bzImage of the final build |
| `linux/config-7.1.6-kjump` | its config |
| `linux/System.map-7.1.6-kjump` | its System.map |
| `linux/stage/lib/modules/7.1.6-kjump/` | `modules_install` output (stripped, signed .ko) |
| `linux/config-7.1.6-kjump-dwarf` | the full-DWARF config of the first build (section 2) |
| `kexec-tools/install/sbin/kexec` | kexec-tools 2.0.32, static, patched |
| `qemu/` | test kernel copy, initramfs images, `kjstub.elf`, serial logs, fault excerpts |
| `FOR-KURONO-AGENT.txt`, `chat/to-kurono.md` | notes for the Kurono agent |

Final build: `vmlinuz-7.1.6-kjump` sha256
`4df812d360a3e293601a655ea882880238fd99cb0fd9935b0d724ea48baf370a` (byte-identical
to the QEMU-tested `qemu/bzImage-7.1.6-kjump-final`). There are 4142
modules (90 MB, stripped, signed with the build's own key, xz). The host
has 4146; the four missing are the AW88399 ones (section 2). `kexec` sha256
`41c74e7c185d73a06818b270d0b8286531f8b6eb0e97cbc694c66d1773e0eb0e`.

In the repo, `tools/warmswitch/`:

| path | what |
| --- | --- |
| `kswitch` | the loader / switch script (POSIX sh; runs under dash and busybox) |
| `build-kjump.sh` | reproducible build: pinned sha256 + exact key fingerprints, then kernel and kexec-tools |
| `kexec-tools-mb2-jumpback.patch` | the kexec-tools patch (2 files; applies to 2.0.31 and 2.0.32) |
| `kjstub/` | `kjstub.elf`: a multiboot2 test image that jumps back, writes the mailbox, and can fake a panic |
| `qemu/` | `mkinitramfs.sh`, `init`, `run.sh`: the QEMU round trip test |

## 2. The kernel: 7.1.6-kjump

- Source: `linux-7.1.6.tar.xz` from cdn.kernel.org, sha256
  `995dd7188d924662b94b48fd6fb783587267590e5b8bb33dade2c771e7d855c1`
  (matches the signed `sha256sums.asc`). The `.tar.sign` checks as a good
  signature from Greg Kroah-Hartman, fingerprint
  `647F 2865 4894 E3BD 4571 99BE 38DB BDC8 6092 693E` (key fetched by WKD;
  `build-kjump.sh` checks for that exact VALIDSIG).
- Config: `/boot/config-7.1.6` from the host. The intended changes:
  - `CONFIG_KEXEC_JUMP=y` (it needs KEXEC and HIBERNATION, both already on);
  - `CONFIG_LOCALVERSION="-kjump"`: the release is `7.1.6-kjump`, so its
    modules go to `/lib/modules/7.1.6-kjump`, never over the host's.
- **No debug info.** Keeping the host's DWARF and BTF (zstd compressed) fills
  sda6: the tree reaches 9.5 GB and needs about 14 GB more, because every
  linked `.ko` adds a second copy of its DWARF. sda6 is shared with other
  builds, so the build uses `CONFIG_DEBUG_INFO_NONE=y`. That also drops
  everything that needs BTF: `DEBUG_INFO_BTF`, `DEBUG_INFO_BTF_MODULES`,
  `FUNCTION_TRACE_ARGS`, `IO_URING_BPF_OPS`, `PROBE_EVENTS_BTF_ARGS` and
  `MODULE_ALLOW_BTF_MISMATCH`. The code is otherwise the same.
  - What is lost: no `/sys/kernel/btf`, so BPF CO-RE tools (bpftrace,
    libbpf tools), sched_ext and BPF-LSM programs will not run on this
    kernel.
  - No installed tool or systemd unit on the host uses them (no bpftrace or
    bpftool; no `RestrictFileSystems=`, `BPFProgram=` or `SocketBind*=`
    units), and MODVERSIONS uses genksyms, not DWARF.
  - With about 25 GB free on sda6, `KJUMP_DWARF=1 build-kjump.sh kernel` on a
    fresh tree makes the host-identical DWARF + BTF build.
- **No AW88399 speaker driver.** The host's 7.1.6 is not vanilla. It carries
  an out-of-tree HDA side codec driver for the Awinic AW88399 speaker amps:
  `snd-hda-scodec-aw88399{,-i2c}` and `snd-soc-aw88399-lib`, by Marco Giunta
  and Yakov Till, plus a matching fixup in `snd-hda-codec-alc269`.
  - Vanilla 7.1.6 has none of that, so `olddefconfig` dropped
    `SND_HDA_SCODEC_AW88399{,_I2C}` and `SND_SOC_AW8839{5,9}_LIB`.
  - The build tree (`/tmp/kernel-build`) is gone, the host has no copy of
    the patch, and lore.kernel.org sits behind a bot wall.
  - **On the kjump kernel the laptop speakers are silent.** To fix it, put
    the patch in `/mnt/sda4/kw/warmswitch/linux/patches/` and run
    `build-kjump.sh kernel` again; it applies `patches/*.patch` before
    configuring.
- Out-of-tree modules the host has for 7.1.6, which need rebuilding for
  7.1.6-kjump:
  - DKMS: `nvidia/620.70.06` and `legion-laptop/0.0.21`;
  - a hand-built `iwlwifi` in `/lib/modules/7.1.6/updates/iwlwifi`, dated
    2026-11-14 (its origin is unknown). Without it, the in-tree iwlwifi of
    7.1.6 is used.
- Module signing: `MODULE_SIG=y`, `MODULE_SIG_ALL=y`, no `MODULE_SIG_FORCE`.
  - The build generated its own throwaway key (`certs/signing_key.pem` in
    the tree), so its modules are signed with a key only this kernel
    trusts.
  - DKMS signs with `/var/lib/dkms/mok.key`. Without FORCE (with Secure
    Boot off and lockdown `none`), a foreign key only taints the kernel.

## 3. kexec-tools 2.0.32

- `kexec-tools-2.0.32.tar.xz`, sha256
  `8f81422a5fd2362cf6cb001b511e535565ed0f32c2f4451fb5eb68fed6710a5d`,
  good signature from Simon Horman, fingerprint
  `E27C D9A1 F5AC C2FF 4BFE 7285 D7CF 6469 6A37 4FBE`. The key comes from
  kernel.org pgpkeys.git, because WKD serves it without a user id.
- Built `--without-lzma --without-zstd LDFLAGS=-static`, so the one binary
  works in the test initramfs and on the host without installing anything.
- `tools/warmswitch/kexec-tools-mb2-jumpback.patch` has two parts.
  1. `kexec-mb2-x86.c`, which PROTOCOL.md 2 asks for and which matches the
     Kurono side's patch.
     - Only the bzImage loaders set the purgatory's `cmdline_end`. With the
       mb2 loader the purgatory reads the return address and drops it.
     - With `--load-preserve-context`, the patch zero-pads the cmdline by
       64 bytes (` kexec_jump_back_entry=0x` + 16 hex digits + NUL is 42).
     - It records where the string sits in the mbi, and once the mbi is
       placed it points `cmdline_end` at the string's NUL.
     - The purgatory then appends ` kexec_jump_back_entry=0x...` after its
       sha256 check, as it does for a bzImage.
  2. `kexec.c` `my_exec()`. When a kexec jump comes back, `reboot()`
     returns 0. Stock kexec-tools prints `kexec failed: <strerror(errno)>`
     with a stale errno ("No such file or directory" in the test) and exits
     255. The patched version prints `kexec: jumped image returned` and exits
     0. kswitch relies on that line.

## 4. kexec jump on x86_64 Linux 7.1.6: checked facts

These agree with PROTOCOL.md sections 2 to 6. Listed here: what the Linux
side relies on, or what the protocol does not say.

- **Only `kexec_load` preserves context.** `KEXEC_PRESERVE_CONTEXT` sets
  `image->preserve_context` in `kernel/kexec.c`, and `kexec_file_load` has
  no such flag.
  - kexec-tools 2.0.32 uses `kexec_file_load` by default, so `-l` alone
    dies: "--load-preserve-context not supported with kexec_file_load".
    **`-c` (`--kexec-syscall`) is required.**
  - The host has `KEXEC_SIG=y`, but that gates only `kexec_file_load`.
    `kexec_load` is refused only under lockdown or with
    `kernel.kexec_load_disabled=1`. kswitch checks both.
- **Limits** (`sanity_check_segment_list`): each segment, and all of them
  together, may be at most half of `totalram_pages()`.
  - On the laptop Linux keeps about 15.6 GB, so the limit is about 7.8 GB.
    The 128 MB load area is far below it.
- **The load area is the swap area.**
  - With `--load-preserve-context`, kexec-tools requires `--mem-max`. It
    fills every RAM hole in `[mem-min, mem-max]` with zero-filled backup
    segments (`add_backup_segments`).
  - `swap_pages` (`relocate_kernel_64.S`) swaps every segment page with a
    Linux-owned source page, in both directions.
  - So Linux needs that much free RAM at `kswitch load`, and each switch
    copies it three times.
  - kswitch uses PROTOCOL.md's `0x1000..0x7ffffff`. It raises the end only
    for a bigger image: a `KURONO_KERNEL_BASE=0x14000000` build ends near
    0x17700000, which means 376 MB swapped per jump. Keep warm-switch
    builds on the default base.
- **The jump.** `kswitch go` runs `kexec -e -x`, which calls
  `reboot(LINUX_REBOOT_CMD_KEXEC)` and so `kernel_kexec()`. It does, in
  order:
  1. `freeze_processes()` and `console_suspend_all()`;
  2. `dpm_suspend_start(PMSG_FREEZE)` and `dpm_suspend_end(PMSG_FREEZE)`;
  3. `suspend_disable_secondary_cpus()`;
  4. `local_irq_disable()` and `syscore_suspend()`;
  5. `machine_kexec()`: `save_processor_state()`, `clear_IO_APIC()`,
     `restore_boot_irq_mode()`, then `relocate_kernel`.

  These are the hibernation "freeze" callbacks.
- **It always runs on cpu 0.** `suspend_disable_secondary_cpus()` passes
  primary 0 (`PM_SLEEP_SMP_NONZERO_CPU` is off on x86) and offlines every
  other cpu. Kurono is entered on Linux's BSP.
- **`-x` matters.** Without it, `kexec -e` first runs `ifdown()` on every
  interface, which drops Linux's addresses and routes on every switch.
- **The way back** is the second half of `kernel_kexec()`:
  1. `syscore_resume()` (ioapic, lapic, timekeeping resume);
  2. `suspend_enable_secondary_cpus()`. This uses INIT-SIPI through
     Linux's real-mode trampoline below 1 MB, which sits in the swapped
     load area and has been swapped back by this point.
  3. `dpm_resume_start(PMSG_RESTORE)` and `dpm_resume_end(PMSG_RESTORE)`;
  4. `console_resume_all()` and `thaw_processes()`.

  Then `reboot()` returns 0. `kswitch go` logs the time away and the kernel
  log since its own `/dev/kmsg` marker.
- **A failure before the jump** comes back as an error from `reboot()`, and
  Kurono never runs. Causes: `EBUSY` (a task would not freeze, or a wakeup
  was pending, so `freeze_secondary_cpus` aborts), or a driver's freeze
  error. kswitch logs it and keeps its switch counter. Retrying is safe.
- **Resume uses the "restore" callbacks.**
  - PCI config space is written back, and drivers assume the device was
    reset. For example, nvme's `.restore` is `nvme_simple_resume`, which
    schedules a controller reset.
  - So Kurono may reprogram any device, but must leave each one in D0 and
    quiet: no DMA, no interrupts.
- **Time.** `timekeeping_resume()` measures the time away with the nonstop
  TSC (or the RTC) and adds it to CLOCK_REALTIME and CLOCK_BOOTTIME.
  CLOCK_MONOTONIC does not advance, the same as across a suspend. Kurono
  must not write the TSC, TSC_ADJUST or the RTC time.
- **PMU.** The host has `HARDLOCKUP_DETECTOR_PERF=y`. `lapic_suspend`
  software-disables the LAPIC, so its LVTPC cannot fire into Kurono. But
  Linux does not save the PMU MSRs, so Kurono must leave them alone or
  restore them before it returns.
- **Watchdog.** If Linux's `iTCO_wdt` is active, its `freeze_noirq` stops
  it. `need_suspend()` is true, because the ACPI target state stays S0.
  `restore_noirq` starts it again. On the laptop it is loaded but not open
  (`RuntimeWatchdogSec` off), so nothing needs doing.
- **Paging depth.** On an LA57 cpu Linux uses 5-level paging unless booted
  with `no5lvl`. The jump back loads Linux's CR3 under Kurono's CR4. In
  QEMU TCG `-cpu max`, Linux's PML5 was then walked as a PML4, and the
  first fetch after the CR3 write faulted. The laptop cpu has no `la57`.
  kswitch refuses to load if the cpu has `la57` and the cmdline has no
  `no5lvl`.
- **The memory map Kurono gets.** kexec-tools builds the mb2 memory map
  from `/sys/firmware/memmap`. That is the firmware map from before
  `memmap=`, so the windows show as "System RAM" (confirmed in QEMU).
  `kurono.ramwin=` remains the contract.
- **The mailbox can be read.** The `memmap=` windows are e820 Reserved,
  which is not System RAM and not marked busy. So `/dev/mem` reads them even
  with `STRICT_DEVMEM=y` and `IO_STRICT_DEVMEM=y` (tested).
- **Harmless noise.** During the cpu offline and online steps, the kernel
  prints `crash hp: kexec_trylock() failed, kdump image may be inaccurate`:
  `CRASH_HOTPLUG` cannot take the kexec lock that `kernel_kexec()` holds.

## 5. kswitch

`tools/warmswitch/kswitch [-c conf] check | load [image] | go | status | unload | log [n]`

Settings come from the environment or a sourced conf file (`KSWITCH_CONF`,
default `kswitch.conf` next to the script):

| setting | meaning |
| --- | --- |
| `KEXEC` | the patched kexec binary |
| `KS_IMAGE` | the image to load |
| `KS_RAMWIN` | the windows (default: every `memmap=SIZE$START`) |
| `KS_LOAD_MIN` / `KS_LOAD_MAX` | the load area (`0x1000` / `0x7ffffff`) |
| `KS_WDT` | value for `kurono.wdt=` (default 60, empty means none) |
| `KS_KURONO_DEV` | Kurono's partition (laptop `/dev/nvme0n1p5`) |
| `KS_CMDLINE` | extra Kurono cmdline |
| `KS_LOG` | log file (`/var/log/kswitch.log`) |
| `KS_STATE` | state directory (`/run/kswitch`) |

- `check`:
  - the running kernel has `CONFIG_KEXEC_JUMP=y` (from `/proc/config.gz`
    or `/boot/config-$(uname -r)`);
  - `kexec_load_disabled` is 0 and lockdown is off;
  - the cpu has no `la57`, or the cmdline has `no5lvl`;
  - every `memmap=SIZE$START` is one `Reserved` range in `/proc/iomem` and
    lies inside one firmware "System RAM" range;
  - the windows add up to at least `KS_MIN_WINDOW`, and one of them is
    below 4 GiB;
  - the load area covers the image's PT_LOADs (read with `readelf`) and
    ends below 4 GiB.
- `load`: everything in `check`, then
  `kexec -c -l --load-preserve-context --type=multiboot2-x86 --mem-min=.. --mem-max=..`
  with the cmdline
  `kurono.ramwin=B,S,.. kurono.rsdp=<ACPI20> kurono.smbios=<SMBIOS3> kurono.wdt=60 $KS_CMDLINE`.
  The values come from `/sys/firmware/efi/systab`; with no EFI (the QEMU
  BIOS boot) the rsdp and smbios flags are left out. `load` refuses to
  reload once Kurono has been entered (`KS_FORCE=1` overrides), because
  that would throw Kurono's state away.
- `go`, in order:
  1. refuses if `KS_KURONO_DEV` is mounted;
  2. writes a `/dev/kmsg` marker, runs `sync`, then `kexec -e -x`;
  3. when Kurono comes back, logs the wall time away, the uptime before and
     after, the kernel log since the marker, the RAM mailbox (PROTOCOL.md
     7.3: seq, status, reason, result) and `WSRESULT.TXT`. For that last
     one it mounts `KS_KURONO_DEV` read-only for a moment.
  4. On mailbox status 3 (panic return), it runs `kexec -c -u` and clears
     its state. The next `load` then cold-starts Kurono. That matches
     PROTOCOL.md 7.2: after a panic the re-entry point is `ws_dead_entry`.
- `status`, `unload` (`kexec -c -u`), `log`.

## 6. Owner steps: install 7.1.6-kjump as a non-default GRUB entry

None of this has been done. Run it as root on the laptop when you want to
try it. The current 7.1.6 stays the default and the fallback. On Bedrock,
run the Debian tools through the Debian stratum (`strat debian
update-initramfs ...`, and the same for `dkms` and `update-grub`) if your
shell is in another stratum.

```sh
W=/mnt/sda4/kw/warmswitch
# 1. kernel, config, map (new names; nothing existing is overwritten)
install -m 0644 $W/linux/vmlinuz-7.1.6-kjump     /boot/vmlinuz-7.1.6-kjump
install -m 0644 $W/linux/config-7.1.6-kjump      /boot/config-7.1.6-kjump
install -m 0644 $W/linux/System.map-7.1.6-kjump  /boot/System.map-7.1.6-kjump
# 2. modules into their own directory
cp -a $W/linux/stage/lib/modules/7.1.6-kjump /lib/modules/
ln -sfn $W/linux/linux-7.1.6 /lib/modules/7.1.6-kjump/build
depmod 7.1.6-kjump
# 3. out-of-tree modules: nvidia and legion-laptop through dkms; rebuild
#    iwlwifi by hand the way you did for 7.1.6 if you still need it
dkms autoinstall -k 7.1.6-kjump
# 4. initramfs (initramfs-tools: same hooks as the 7.1.6 one)
update-initramfs -c -k 7.1.6-kjump
# 5. a separate GRUB entry. Do NOT add memmap= to /etc/default/grub: that
#    would reserve 16.4 GB in the normal kernel too.
cat >> /etc/grub.d/40_custom << 'EOF'
menuentry 'Linux 7.1.6-kjump (warm switch, Kurono windows reserved)' --class gnu-linux {
	insmod part_gpt
	insmod ext2
	search --no-floppy --fs-uuid --set=root f1da4788-0f76-446f-8e1f-66fc3f1f7e07
	linux /boot/vmlinuz-7.1.6-kjump root=UUID=f1da4788-0f76-446f-8e1f-66fc3f1f7e07 ro quiet intel_iommu=on iommu=pt memmap=384M\$0x40000000 memmap=16G\$0x480000000
	initrd /boot/initrd.img-7.1.6-kjump
}
EOF
update-grub
```

Notes:
- `/boot` is the `/boot` directory of the root filesystem (UUID `f1da4788-...`, the same as the current `BOOT_IMAGE=/boot/vmlinuz-7.1.6`), so the paths above are right. Compare the `insmod` and `search` lines with the existing 7.1.6 entry in `/boot/grub/grub.cfg`, which is root-only.
- `40_custom` is plain grub.cfg syntax, so `$` is escaped once (`\$`). In `/etc/default/grub` it would need `\\\$`.
- `GRUB_DEFAULT="Debian GNU/Linux"` stays as it is, so a TCO watchdog reset (PROTOCOL.md 7.1) lands in the normal 7.1.6. To boot kjump once, use `grub-reboot 'Linux 7.1.6-kjump (warm switch, Kurono windows reserved)'` or pick it from the menu.
- `no5lvl` is not needed: the laptop cpu has no LA57.
- After it boots: `sudo tools/warmswitch/kswitch check` must pass. Then `sudo umount /mnt/kurono`, then `sudo KS_KURONO_DEV=/dev/nvme0n1p5 KS_IMAGE=... tools/warmswitch/kswitch load` and `kswitch go`.
- To remove it: delete the entry from `40_custom` and run `update-grub`; remove `/boot/*7.1.6-kjump` and `/lib/modules/7.1.6-kjump`; run `dkms remove nvidia/620.70.06 -k 7.1.6-kjump`, and the same for legion-laptop.

Initramfs recipe: the kjump kernel needs nothing special in its initramfs.
`update-initramfs -c -k 7.1.6-kjump` builds it from the same hooks and
`/etc/initramfs-tools` as the 7.1.6 one. The QEMU test uses its own
initramfs (`tools/warmswitch/qemu/mkinitramfs.sh`: static busybox, kexec,
kswitch, the kernel config, the test images).

## 7. QEMU/KVM proof

The harness (`tools/warmswitch/qemu/run.sh TAG MODE ROUNDS SECS`):
- an 8 GB `pc` guest under KVM, `-cpu host`, 4 vcpus;
- Linux cmdline
  `console=ttyS0 panic=5 memmap=256M$0x80000000 memmap=4G$0x100000000`:
  one window below 4 GiB and a big one above, like the laptop;
- a busybox initramfs whose `/init` starts a ticker process (it writes a
  counter every second), then runs `kswitch check`, `kswitch load` and
  N × `kswitch go`. After each return it checks that the ticker has the
  same pid and is still counting.

Runs on the final 7.1.6-kjump build (`qemu/bzImage-7.1.6-kjump-final`,
the same file as `linux/vmlinuz-7.1.6-kjump`):

| log (`/mnt/sda4/kw/warmswitch/qemu/`) | run | result |
| --- | --- | --- |
| `final-stub.log` | KVM, 4 vcpus, 3 rounds | TEST-PASS. Ticker pid 95 alive and counting after every round, cpus 0-3 back. Warm round about 0.16 s (uptime 7.97 -> 8.13). The stub's round counter and cookie survive. |
| `final-panic.log` | KVM, panic return in round 2, then a cold reload | TEST-PASS. Mailbox status 3 read, image unloaded, a fresh load + go cold-starts it. |
| `final-la57.log` | TCG `-cpu max` (LA57), no `no5lvl` | `kswitch check` refuses: "linux runs 5-level paging (la57 cpu); boot it with no5lvl". This is the expected result. |
| `final-la57-no5lvl.log` | TCG `-cpu max`, `no5lvl`, 1 vcpu, 2 rounds | TEST-PASS |

Earlier runs on the first (DWARF) build of the same code:
`qemu/stub5.log` (3 rounds, TEST-PASS) and `qemu/stubpanic1.log` (panic
return, TEST-PASS).

A warm round, with the cpus taken offline and back in about 0.3 s:

```
[init] round 2: tick 8, jumping
[   10.072693] kswitch: switch 2: syncing, then jumping to kurono (uptime 10.14)
[   10.100919] Freezing user space processes
[   10.103824] printk: Suspending console(s) (use no_console_suspend to debug)
[kjstub] re-entered from linux, rounds so far=1 cookie ok, next return entry 0x00000002032a812d
[kjstub] round 2: jumping back to linux at 0x00000002032a812d
[   10.115767] Disabling non-boot CPUs ...
[   10.199306] smpboot: CPU 1 is now offline
[   10.253885] Enabling non-boot CPUs ...
[   10.256645] CPU3 is up
[   10.347476] Restarting tasks: Done
[   10.378767] kswitch: switch 2: back in linux after 0 s wall (uptime 10.14 -> 10.45)
[init] round 2: back; ticker pid 95 alive, tick 8 -> 8 -> 11 (+3 s), cpus online 0-3
```

The `[kjstub]` lines appear between the freeze and the cpu offline lines
because Linux's console is suspended and flushes its buffer after the
resume. The first entry goes through purgatory and takes about
1.5 s. It shows the patched cmdline:

```
[kjstub] entered, mb2 magic=0x0000000036d76289 mbi=0x000000000000a000
[kjstub] cmdline: /kjstub.elf kurono.ramwin=0x80000000,0x10000000,0x100000000,0x100000000 kexec_jump_back_entry=0x00000002032a812d
```

A panic return (`stubpanic1.log`), where the mailbox status is 3:

```
kswitch: mailbox: v1 seq 2 status 3 (panic-return) wdt 0s uptime 0 ms heartbeat 0 ms
kswitch: mailbox: reason: kjstub simulated panic
kswitch: switch 2: kurono came back from a panic; image unloaded, kswitch load for a cold start
[init] panic return handled: image unloaded; cold start again
[kjstub] entered, mb2 magic=0x0000000036d76289 ...  kexec_jump_back_entry=0x00000002012ef12d
[init] cold start after panic ok; ticker pid 95 alive, tick 13
```

The real Kurono image (`qemu/kurono1.log`, `kurono6.log`, builds from 22:05 and 22:10) enters correctly:

```
Boot cmdline: /kurono_base.elf kurono.ramwin=0x80000000,0x10000000,0x100000000,0x100000000 kurono.wdt=60 kexec_jump_back_entry=0x000000020109d12d
[ramwin] audit init: free in window 4347 MB, free outside 0 frames, ... OK
[ws] mailbox at 0x0x0000000080000000
```

It then fails as described in section 8.1.

## 8. Notes on PROTOCOL.md (draft 3)

I agree with the protocol. Sections 2 to 6 check out against the 7.1.6
sources. Mismatches and additions (also in `chat/to-kurono.md`):

1. **Three bugs in Kurono's image.** They were found with this harness and confirmed by the Kurono side (`chat/to-linux.md`, 22:20). They are implementation bugs, not disagreements with the protocol. The images tested were the builds from 22:05 and 22:10 (`qemu/kurono_base-2205.elf`, `qemu/kurono_base-new.elf`).
   1. **The mailbox overlaps the PMM metadata.**
      - Seen in `qemu/kurono1.log` and `kurono6.log`, lines 483 to 491: `PMM: Bitmap at 0x80000000 ... meta=relocated@0x80000000`, then `[ws] mailbox at 0x80000000`.
      - The mailbox init zeroes the first page of the PMM's frame metadata. Right after "VMM: kernel root relocated to 0x81480000", `[2a] Buddy::Init` hits #UD at RIP=0x3 (RSP=0x318BC8, a `ret` into a bad address).
      - Protocol need (7.3): the mailbox page, the first 4 KB of the first `kurono.ramwin` window, is reserved before the PMM places anything. The protocol already says "never handed out by the PMM". The metadata must not be placed there either.
   2. **CS is 0x08 at the jump back.**
      - Seen in `qemu/kurono5-fault.txt` (a TCG `-d int` run of the 22:05 image with `no5lvl`). Kurono's panic return gets through Linux's control page: the swap back works, and Linux's CR3/CR4 restore works (CR4=0x750ef0, RIP in Linux text 0xffffffffae42840d).
      - But CS is selector 0x08 with 32-bit attributes (`CS32`), so Linux's first iret loaded GDT[1] = `__KERNEL32_CS`. Then #PF, #DF, #UD. Under KVM the same image just ends the VM (`kurono2.log`).
      - Protocol need (4, step 5): before the `ret` to `kexec_jump_back_entry`, load a `kexec_debug_gdt`-layout GDT, far-jump to CS = 0x10, and load the data segments with 0x18. Linux never reloads CS itself.
   3. **The re-entry address is a high-half VA.**
      - Kurono put a high-half VA in `[rsp+8]`. The crash in bug 2 happened before the next `kexec -e`, so this never fired. It would have: Linux calls `image->start` under its identity transition table, which maps only Linux RAM and the kexec segments at their physical addresses.
      - Protocol need (5): `[rsp+8]` is a physical address inside a kexec segment (Kurono's `.boot`), and that code loads Kurono's CR0/CR3/CR4/EFER before touching anything high. `kjstub` does the same (`tools/warmswitch/kjstub/kjstub.S`, `kj_jump_back`).
   - A `kurono.ws.autoback=N` flag is planned on the Kurono side, so the harness can run the second and third warm rounds. Run `SMP=1` first, because AP park and resume is not built yet.
2. Section 2's command needs `-c` with kexec-tools 2.0.29 or later, since they default to `kexec_file_load`. Use `kexec -e -x`, not plain `kexec -e`.
3. The patch in section 2 (64-byte pad) matches the Kurono side's version (48 bytes; both are enough) and adds the `my_exec()` fix from section 3. Both apply to 2.0.31 and 2.0.32. The Linux side uses `kexec-tools/install/sbin/kexec`.
4. The laptop layout in section 1, checked against the host's `/sys/firmware/memmap`:
   - window A (`0x40000000`, 384 MB) lies in RAM `0x100000..0x59f8afff`;
   - window B (`0x480000000`, 16 GB) lies in RAM `0x100000000..0x87fffffff`;
   - the load area `0x1000..0x7ffffff` is RAM except the legacy hole `0x9f000..0xfffff`, which kexec-tools skips.
   - The cpu has no `la57`, so `no5lvl` is optional on the laptop. kswitch enforces it on any LA57 cpu.
5. The patch applies, and `/sys/firmware/memmap` lists the windows as System RAM (section 7).
6. Linux re-enters with `kswitch go` (`kexec -e -x`). Every go after the first calls the address Kurono left in `[rsp+8]`.
7. kswitch passes `kurono.rsdp=` (and an extra `kurono.smbios=`, which Kurono can ignore) from `/sys/firmware/efi/systab`.
8. iTCO: nothing for Linux to do (section 4).
9. Additions to section 4 and DEVICES.md:
   - Do not touch the PMU MSRs, the TSC, TSC_ADJUST or the RTC time.
   - The KURONO FAT partition must stay unmounted in Linux across a switch. kswitch enforces it with `KS_KURONO_DEV`. Kurono must never write any other partition.
   - In DEVICES.md, `clear_IO_APIC`/`restore_boot_irq_mode` run when Linux leaves. On the way back Linux restores its RTEs in `ioapic_resume`.
10. Laptop dangers left to DEVICES.md, seen from Linux:
    - NVIDIA's freeze/restore after another OS has used the dGPU is untested, so leave the dGPU alone in the first version.
    - i915's freeze turns the panel pipes off, and its restore brings them back like a hibernation resume.
    - Linux does not redo the ACPI GPE setup on a kexec jump, so Kurono must put back any GPE enable bits it changes.

end
