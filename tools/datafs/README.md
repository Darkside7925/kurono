# tools/datafs - QEMU test rigs for the data volume

Every rig takes one command, uses images/logs only in `$HOME/kw/runs/`
(never `/tmp`), takes one of the five shared `runs/.vm.lock.N` slots per VM, and
never touches a real disk. Each prints `PASS`/`FAIL` lines and exits non-zero on
failure. `all.sh` runs the whole set in one go.

| rig | command | PASS means |
| --- | --- | --- |
| `mkdisk.sh` | `mkdisk.sh OUT [nvme\|sata] [old\|datafs]` | GPT disk built: KURONO FAT32 from a worktree pack (`mktestdisk.sh` recipe), optional KURONO-LINUX (`LINUX=1`, 1 GiB `ext4img.sh` volume), and in `datafs` mode KURONO-DATA ext4 (4K blocks, 64 MiB journal, driver feature set, skeleton dirs) + `DATAFS.CFG` in the KURONO root (`fs=ext4 part=<lowercase PARTUUID> state=ready journal=1`); embedded KURONO-DATA `e2fsck -fn rc=0`. `old` builds today's layout with KURONO.KFS and no KURONO-DATA/DATAFS.CFG. `FIREFOX_TAR=` places the tar on KURONO. Sidecars: `OUT.bus`, `OUT.layout`, `OUT.parts`. |
| `boot.sh` | `boot.sh WT TAG DISK SECS "flags"` | Worktree kernel boots DISK via grub multiboot2 (bus from `DISK.bus` / `BUS=nvme\|sata`, `KERNEL=` for an alternate ELF e.g. `build/kurono.elf`), takes a VM slot, reports `panics: 0` and whether the VM exited on its own / watchdog / `STOP_RX`. `SNAP_AT_RX`/`SNAP_OUT`/`SNAP_DELAY` take a mid-boot screenshot. Defaults include `kurono.boot.nodecide=1` so short grub boots don't accumulate KBOOT.CFG recovery fail-streak. |
| `persist.sh` | `persist.sh WT [TAG]` (`BUS=sata` for sata) | Boot 1 writes ring-3 files under EVERY mounted prefix (`/home /root /opt /apps /etc /var /srv`, incl. an empty and a 10400-byte file), the kernel writes `/etc/kurono/ui.conf`, `/etc/passwd`, `/etc/shadow`, `/etc/kurono.conf`, `/etc/hostname`, clean power-off, `e2fsck -fn KURONO-DATA rc=0`; host debugfs confirms every ring-3 file and every kernel `/etc` file is on the ext4 image with the right content. Boot 2 verifies every ring-3 file byte-for-byte through the mounted tree, kernel loads ui.conf with NO "wrote default config" rewrite, clean power-off, `e2fsck -fn rc=0`, debugfs confirms the files again. 0 panics. |
| `powercut.sh` | `powercut.sh WT [N=10]` (`CUT_FLAGS=` only on the write boot) | N cuts (journal on): write loop writes `/home/user/powercut/start.txt`, runs `busybox sync` (sync(2) commits+flushes mounted volumes), logs `CUT START`, then is killed at a random point. **Host leg** on the untouched killed image (journaled-session rule): state clean + needs_recovery clear -> `e2fsck -fn` rc 0 on the UNTOUCHED image BEFORE any `-fy`; needs_recovery set -> `e2fsck -fy` replay then `-fn` rc 0; not clean + no needs_recovery (journal-off/bypass) -> old path counted separately; 0 structural findings; volume has the workload files. **Next-Kurono-boot leg** on the SAME killed disk with no host e2fsck in between: kernel mounts KURONO-DATA read-write (journal replayed if needed), sync'd `start.txt` present, a new file writes+reads on the volume, clean power-off, then host `e2fsck -fn` rc 0, 0 panics. Both tallies printed separately; `POWERCUT: PASS` needs both. A failing cut's untouched killed-volume image is copied to `runs/keep_<WT>_<TAG>_<i>.img`. |
| `upgrade.sh` | `upgrade.sh WT [TAG]` (`UPGRADE_DATA=empty\|ext4\|none`, `UPGRADE_MKFS=driver\|host`) | Old boot (b2f0ec5b kernel + pack snapshots in runs/) writes its fixture and cleanly saves KURONO.KFS (KFS2 magic). A KURONO-DATA GPT partition is added (`empty` = kernel formats it with `kurono.datafs.format=1`; `ext4` = preformatted empty ext4, `UPGRADE_MKFS=host` = plain host `mkfs.ext4 -L KURONO-DATA` with no -O; `none` = `kurono.datafs.mkpart=1`). Migration boot: guest verifies all 7 files (and creates/deletes files + an open-unlink-close orphan), `DATAFS.CFG state=ready` with the KURONO-DATA PARTUUID, KURONO.OLD kept with the exact pre-migration KFS sha256, KURONO.KFS renamed away, `e2fsck -fn rc=0`, debugfs sees home/apps/opt files. Boot 2 from ext4 verifies the same with no format flag, clean shutdown, e2fsck rc 0, OLD untouched. Boot 3 with `kurono.datafs=kfs`: log says KURONO.OLD renamed back, old KFS serves `/home` and `/root`, KFS2 magic back, OLD gone, clean shutdown, 0 panics. |
| `firefox.sh` | `firefox.sh WT [TAG]` | Boot 1: Firefox installed from `FIREFOX.TAR` (cached `runs/datafs-FIREFOX.TAR`) into `/apps` on KURONO-DATA, page1 loads (local host http), page JS sets localStorage+cookie and beacons to the host log, `kurono.ffpref` lands in `/apps/firefox/firefox.cfg` on the volume, screenshot after `[KWPAINT]` has the page's orange background, clean shutdown, `e2fsck -fn rc=0`, `places.sqlite` on the volume contains page1 URL. Boot 2: no FIREFOX.TAR/install/download lines, page2 loads and its beacon reports the stored localStorage/cookie value (profile survived), screenshot paints, clean shutdown, `e2fsck -fn rc=0`, places.sqlite contains page2 URL, 0 panics. |
| `fresh.sh` | `fresh.sh WT TAG [fresh\|kfs\|all]` | On a sparse 1.9 TB disk built from the owner's partition table numbers (Windows, MSR, two ESPs, Debian, swap, WinRE, 25.4 GB gap). `fresh`: the setup runs from a FAT32 stick with the setup EFI loader and kernel files under OVMF with the test disk as nvme; installs with no datafs flag (`DATAFS.CFG` ext4 ready, no `KURONO.KFS`, no `KFLAGS.TXT`), first boot with the account step, use (files on `KURONO-DATA`), `kurono.datafs=kfs` given and ignored, power cut under a 400-file workload and the promised files right on the next boot, `DATAFS.CFG` deleted and written again, reinstall over it after confirmation, use again. `kfs`: an old-way install stays on `KURONO.KFS` with no flag, the move Settings asks for (`state=wanted`, `KURONO.OLD` kept), the same with a power cut while migrating, and a reinstall that splits the old `KURONO` range with a foreign partition right behind it. After every step `e2fsck -fn`, `fsck.fat -n`, `sgdisk -v` and every other partition's bytes and GPT entry are checked. Env `KEEP=1`. |
| `setupcut.sh` | `setupcut.sh WT [TAG]` (`N=20`, `SEED=1`, `KEEP=1`) | Power cuts during a fresh setup install into the gap, a reinstall over an ext4 install and the split of an old `KURONO.KFS` install, on a compact copy of the owner's table. One recorded setup boot per case (`BLKLOG`); `setupcut.py pickflush` rebuilds the disk at every flush point and 20 random write points between them. After each cut: `sgdisk -p` reads the disk, one of the two GPT copies is valid, every foreign partition's bytes and entry are unchanged; a second setup run finishes and the installed disk boots and passes `e2fsck -fn` rc 0 and `fsck.fat -n` rc 0. A cut that leaves one GPT copy damaged is counted as a table-copy cut and checked only for the good copy and `sgdisk -p` (the setup refuses it). |
| `install.sh` | `install.sh WT [nvme\|sata] [TAG]` (`INSTALL_LAYOUT=datafs\|kfs`, `EXTRA_FLAGS=`) | Auto installer boot on a compact realhw-style GPT disk (7 foreign FAT32/NTFS/ext4/swap partitions made in files, dd'd in, no loop devices, + 6 GiB gap): `[setup] install done`, KURONO FAT32 (`fsck.fat -n` clean, EFI/BOOT/BOOTX64.EFI); in `datafs` layout (default) KURONO-DATA is created (`e2fsck -fn rc=0`, `DATAFS.CFG` ready/PARTUUID match) and the first boot marker lands on it; in `kfs` layout there is no KURONO-DATA/DATAFS.CFG, KURONO.KFS is present (KFS2 magic after first boot), first boot logs kfs mode. The 7 foreign partitions stay byte-identical + same GPT entries by GUID; 0 panics, clean shut downs. |
| `realdisk.sh` | `realdisk.sh WT [TAG]` | The real-disk safety rule on QEMU with `kurono.datafs.fakereal=1`: (a) ready disk + fakereal + no flag boots kfs mode, KURONO-DATA byte-identical, only KURONO.LOG/KURONO.KFS change (listed), DATAFS.CFG unchanged, no KURONO.OLD/KFS rename; (b) upgrade disk (KURONO.KFS + empty ext4 KURONO-DATA, no CFG) + fakereal + no flag: no migration, KURONO-DATA identical, KFS not renamed, no DATAFS.CFG; (c) KURONO.OLD present/no KFS + fakereal + no flag: OLD not renamed back, only KURONO.LOG changes, DATAFS.CFG unchanged; (d) fakereal + `kurono.datafs=ext4`: volume served (mounted read-write) and persist write/read PASS; (e) no fakereal, second QEMU disk with another ext4 KURONO-DATA (no KURONO): log line says ignored, second disk byte-identical, the real KURONO disk is used; (f) install.sh with fakereal/no flag gives the KFS layout and with `kurono.datafs=ext4` the datafs layout. |
| `gates.sh` | `gates.sh WT TAG` (`ONLY=regex`, `E4SECS=30`, `REUSE_DISK=1`) | For each mode `datafs` (default mount) and `kurono.datafs=kfs`, seven fresh-copy gates: devtest (`KSELFTEST: PASS 5/5`), uatest (`[uatest] OVERALL PASS`), storetest `native:foot` (`[storetest] native PASS`), ext4 bench NVMe + SATA (`EXT4BENCH: PASS`), EXT4TEST journal off/on (`EXT4TEST: PASS`). 0 panics; e2fsck -fn rc 0 on the volumes; datafs boots leave KURONO.KFS byte-identical. |
| `all.sh` | `all.sh WT [TAG]` (`JOBS=3`, `POWER_N=10`, `SKIP=regex`) | Runs all rigs in one go (gates, persist nvme+sata, powercut, upgrade empty+ext4, install nvme+sata, firefox, realdisk) with per-rig output under `runs/all_<TAG>_*` and prints one summary line per rig plus the path of the summary file; exit 0 only if every job passed. |

## Rigs for cuts, faults and load (not part of all.sh)

`powercut.sh` kills qemu, and then every write the guest made is on the image. A real SSD may lose
or reorder everything after the last flush. These rigs cover that and the other bad days:

| rig | command | PASS means |
| --- | --- | --- |
| `cutlog.sh` | `cutlog.sh WT [CUTS=200] [TAG]` (`SECS=45 SEED=1 SAVE=K KEEP=1`) | One boot runs with qemu's `blklogwrites`. `cutlog.py` builds CUTS states such a disk can be in: everything before the last flush kept, a random part of the later writes kept (4 KiB pieces; a second pass with torn 512-byte sectors). Each is repaired with `e2fsck` and every file a finished `sync()`/`fsync()` covered must be back byte for byte. The place of a promise in the write log is found through the guest's log lines in KURONO.LOG on the same disk. `SAVE=K` keeps K raw states for `cutboot.sh`. |
| `cutboot.sh` | `cutboot.sh WT DISK.img RAW.img [TAG]` (`CUTS2=30`) | Boots one saved cut state in Kurono with no `e2fsck` before: mounted read-write by Kurono's own replay, every promised file right, new work accepted, clean shutdown, `e2fsck -fn` rc 0. That boot is recorded too and cut CUTS2 times, mostly during the replay and the mount. |
| `migcut.sh` | `migcut.sh WT [CUTS=60] [TAG]` (`SEED=1 BOOTS=4`) | Cuts of the whole disk while KURONO.KFS moves to KURONO-DATA. Before `DATAFS.CFG` says ready, KURONO.KFS must be there unchanged; afterwards the volume must hold every file. BOOTS of the states are booted, must finish the move, and are cut again. |
| `migsmall.sh` | `migsmall.sh WT [TAG]` (`SMALL_MB=40`) | KURONO-DATA is too small for the move: two sessions go on with KURONO.KFS and save there, the screen says so (`runs/WT_TAG_small1.png`); after the volume has grown the move finishes with the newest files, and nothing deleted meanwhile comes back. |
| `stress.sh` | `stress.sh WT mix\|full\|big\|lowmem [TAG]` (`SEED OPS PROCS SECS`) | `workloads/e4stress.c`: parallel create, delete, rename, truncate, shared mappings, hard links, symlinks, holes and big folders; a volume filled to its last block and last inode and used again; a 5 GB file; 512 MB of ram. Checked while running, after a restart, and by the same program on Linux. |
| `ioerr.sh` | `ioerr.sh WT writes\|flush\|reads\|some\|all\|blip [TAG]` | The disk starts to fail under load (`blkdebug`, switched on over QMP). A file whose fsync returned 0 is there afterwards, no panic, the machine still powers off, and the next boot with a good disk mounts and writes. |
| `roserve.sh` | `roserve.sh WT [TAG]` | KURONO-DATA cannot be mounted for writing or its journal is damaged (clean shutdown and crash states): the files are served read-only, every write is refused, the screen says so (`runs/WT_TAG_look1.png`), not a byte of KURONO-DATA changes, and after e2fsck everything goes on. Crash cases add a live committed-uncheckpointed log (busybox test lever `kurono.ext4.jbdstop=1`), then damage its superblock or inject a read error on a block in the middle of the live log; the failed RAM replay is dropped, RECOVER is cleared only in the RAM superblock copy and the disk is untouched. |

`boot.sh` hooks for these: `DOWN_RX=<regex>` presses the power button once the line is in the log (a
clean shutdown; `kurono.power.test=shutdown` works only once per disk), `BLKLOG=<file>` records the
writes, `IOERR=<blkdebug rules>` with `IOERR_RX=<regex>` and `IOERR_FOR=<seconds>` makes the disk fail
after a log line, `BLKDBG=<blkdebug properties>` installs an inject-error rule from boot,
`NVME_BS=4096` exposes the nvme disk with 4096-byte sectors, and `VGA_X`/`VGA_Y` pick the VGA
resolution. `lib.sh` caps `VM_SLOTS` at the five shared locks; never raise it.

More rigs cover single cases. They are not in `all.sh`, and each one runs as a single boot:
`rootmsg.sh` (a blkdebug read error on the FAT root or DATAFS.CFG: a notice is shown and saves
are blocked, or ext4 is still served), `install4k.sh` (a whole install, first boot, e2fsck and
fsck.fat on a 4096-byte-sector nvme: it passes, or refuses clearly before writing when the
installer cannot use the disk), `markertest.sh` (install marker GUID and CRC tests, and wiped
finished installs), `restoremerge.sh` (an old KURONO.KFS backup restored onto ext4 keeps the
newer files, with a power cut in the restored move), `badblock.sh` (a file extent outside
KURONO-DATA: the read and write callbacks reject it, and a rejected write makes the volume
read-only with the notice), `repairksa.sh` (the repair prompt: Enter denies, Tab+Enter approves,
clicks on both buttons, and another prompt still approves on Enter), `shots.sh` (setup layout
and confirm screenshots at 1280x800 and 2560x1600; `ONLY=split_layout` clicks through to the
reinstall layout page with KURONO-DATA), `ovram.sh` (a full, allocatable RAM overlay falls back
to disk replay; `ovmax=` caps it), `cdsave.sh` (a live cd gives no notice, and raw lba 0 store
saves and restores), `gptflush.sh` (the first write_gpt flush fails and the primary table stays
untouched), `usbflush.sh` (a failing usb flush is accepted once), `espswap.sh` (a shared ESP
loader is swapped, with a leftover NEW, full and no-room ESPs, and flush cuts), `path255.sh`
(255-byte names across a restart and limtest), `otherfs.sh` (XFS, LUKS and btrfs magic are
refused, a blank partition is offered), `ovbig.sh` (512 MB RAM and a 130 GiB Linux journal log
over 20 MB), `limtest.sh` (the whole limtest on the data volume) and `final.sh` (the unattended
two-lane final list, resumable in `runs/final`). `storeapps.sh` (foot, then Mousepad three
times on one data volume: installed, opened, e2fsck clean; needs the internet) and `kfslose.sh`
(the KURONO.KFS store: `kurono.kfs.losetest=N` drops every Nth entry of a restore, and the next
save must not delete it; changes in /apps or /opt alone are saved). `synclat.sh` (how long
another program waits during a big msync and sync, on both the default path and with
`kurono.kls.sync=global`). `setupcut.sh` also cuts at every write of the partition table; the
setup goes on by itself after a cut between the two copies, and through Repair
(`kurono.setup.gptfix=1` for the auto driver) when one is damaged. `ONLY=fresh|rein|split` and
`QUICK=1 N=0` run the table and flush cuts alone.

Every rig's "no panic" check also fails on a `[kvfs] RAM-ONLY` line (`lib.sh panic_count`):
a kernel call that hands out ram nodes was given a path on the mounted volume.

**Torn sectors.** With 512-byte tearing a cut can hit the superblock's in-place write, and its
checksum is then wrong. `cutlog.py` counts these apart. Linux refuses such a volume until `e2fsck`
takes a backup superblock; Kurono takes the backup by itself and replays the log.

On the host, without a VM: `tools/ext4host/cutfuzz.sh [SEEDS]` runs the real driver over random work
and cuts it the same way, thousands of cases in a few minutes, with both `e2fsck` and Kurono's own
replay. `MKFS="-b 1024 ..."` takes another volume layout, `FAULT=r|w|m|full` adds failing reads,
failing writes, failing allocations or a full volume.

Helpers: `lib.sh` (slot lock, partition/e2fsck, `mkfs_data_volume`, http
server), `httpd.py` (ephemeral-port static server + optional request log),
`snap.py` / `imgcheck.py` (monitor screendump + paint check), `hashparts.py`
(GPT entries + sha256 by index or `guid=`), `fathash.py` (per-file sha256 of a
FAT32 partition in a disk image via mtools), `workloads/` (guest scripts and
the Firefox pages served over `kurono.gui.script`).

## /etc and /var parity

The data volume serves the kernel's KVFS `/etc` (`/etc/kurono/ui.conf`,
`/etc/passwd`, `/etc/shadow`, `/etc/kurono.conf`, `/etc/hostname`), and the
mount layer's union `/etc` also routes ring-3 writes under `/etc` (and `/var`
when mounted) to the volume. `persist.sh` writes ring-3 files under every
mounted prefix (`/home /root /opt /apps /etc /var /srv`), verifies them through
the mounted tree on boot 2, and checks every ring-3 plus kernel-written file on
the host ext4 image with debugfs.

## Findings worth knowing

- `kurono.ken.enforce=0` is needed for headless guest writes to `/apps`, `/opt`
  (KEN would otherwise pop an admin approval modal).
- Guest verdicts go through `/dev/kmsg` (`[kmsg] pid=N: ...` in serial).
- `sync(2)` on mounted volumes is real now; busybox has no `fsync` applet, so
  guests use `busybox sync` (after the marker write) to make data durable before
  a cut.
- The old b2f0ec5b KFS persists `/home` and `/root` eagerly, `/apps` only on
  Firefox launch (`RestoreApps`), `/opt` saved but not restored; ring-3 `/etc`
  was never in the old KFS save roots. `upgrade.sh` writes its fixture to
  `/home /root /apps /opt`.
- `EXT4TEST`'s new `MOUNTTEST` asserts `f_bsize == 4096`, so KURONO-LINUX is
  built at 1 GiB (`mkdisk.sh LINUX_MB=1024`); `kurono.ext4test.secs=10` trips
  ext4test's own too-little-write-work check, gates keep `E4SECS=30`.
