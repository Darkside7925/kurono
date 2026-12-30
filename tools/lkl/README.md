# LKL on Kurono

LKL (the Linux Kernel Library, https://github.com/lkl/linux) is the real Linux
kernel built as a library that ordinary programs link. Here it runs as a plain
static musl program on KLS, Kurono's Linux syscall layer. So Kurono gets the
kernel's own filesystem drivers (ntfs3, ext4, btrfs, xfs, exfat, f2fs, vfat,
iso9660, udf) without a VM.

## License

LKL is GPL-2.0, like Linux. It stays a separate program: the binaries are
built from upstream source by `build_lkl.sh` and never linked into the
Kurono kernel. When Kurono ships one, it is a pack file like the other big
user programs. The source to offer is the pinned upstream revision in
`build_lkl.sh` plus `kurono_lkl.config`.

## Build

    tools/lkl/build_lkl.sh [WORKDIR]      # default /mnt/sda4/kw/lkl, about 6 GB

The script:

- fetches LKL at a pinned commit, plus argp-standalone (musl has no argp);
- builds a small sysroot with argp and the kernel uapi headers;
- builds `cptofs` (`cpfromfs` is the same binary under that name) as a
  static, non-PIE musl executable (13 MB stripped);
- uses LKL's defconfig plus `kurono_lkl.config` (every filesystem, utf8 as
  the default NLS, so ntfs3 shows unicode names).

## Usage on Kurono

    cpfromfs -i /dev/nvme0n1p3 -t ntfs3 / /tmp/out     # copy everything out
    cptofs   -i /dev/nvme0n1p3 -t ntfs3 newdir /       # copy newdir in

`-i` takes a partition (`/dev/nvme0n1pN`, a window clamped to that
partition) or an image file. `cpfromfs` mounts read-only. Opening a raw
device needs administrator approval.

The kernel's guards still apply:

- With `kurono.diskguard=1`, or any EFI boot, every write outside the KURONO
  partition is refused.
- Every Linux partition found is write-protected for My Linux
  (`kurono.ownlinux=0` lifts that).

ntfs3 refuses read-write on a dirty volume or one whose `$LogFile` needs
replay.

## Tests (QEMU/KVM, image files only)

`test/` holds the rig:

- `upsrv.py 8093` serves the test files to the guest.
- `go.sh TAG SECS SCRIPT FLAGS` boots a kernel with
  `kurono.gui.script=http://10.0.2.2:8093/SCRIPT`.
- `t1.sh` copies files out of image files.
- `t3r.sh` / `t3w.sh` read and write the NTFS/ext4 partitions that `mkdisk.sh`
  adds after KURONO on a copy of the selfhost base image.
- `hashp.sh` hashes partitions before and after.

## Mounting

    klkl list                          partitions, and what LKL may do with each
    klkl mount LINUXDATA &             /mnt/LINUXDATA, read-only (fs auto-detected)
    klkl open /mnt/LINUXDATA           show it in Files
    klkl umount LINUXDATA              flush and unmount
    klkl allow LINUXDATA               admin prompt: LKL may write it (this boot)
    klkl mount LINUXDATA --rw &        read-write
    klkl deny LINUXDATA

`DEV` is a gpt label, `nvme0n1pN` or an image file. Read-write is for Linux filesystems only
(ext4, btrfs, exfat...). NTFS stays read-only. At shutdown every server gets SIGTERM and flushes,
remounts read-only and unmounts.

### The write allowance

Every other system's partition is write-protected (`drivers/foreign_parts.h`),
and every Linux install My Linux finds is guarded too. The exception:

- `klkl allow` puts one partition's unique GPT GUID on this boot's list, after
  an admin prompt.
- Only that partition's LKL server may write it, only while its read-write
  mount is registered, and only inside exactly that partition (the kernel binds
  the mount to the server's block fd window). The writes pass the lists through
  `NVMe::SetTaskBypass`, keyed by the writing task.
- Never KURONO, KURONO-LINUX or KRECOVERY, and never a partition My Linux is
  running. My Linux refuses to start on a partition klkl holds.
- NVMe only: AHCI and USB disks stay read-only through LKL.
- With the disk guard on (`kurono.diskguard=1`), nothing outside KURONO is
  written at all.
- Settings has no page for this yet; the shell command is the way.

## Mounting: design

The goal is that the file manager and the shell browse `/mnt/<label>`.

**Transport: a native KLS mount type that forwards path-based file
operations to one LKL server process (`klkl`) per mounted partition.**

- `klkl` opens `/dev/klkl` and registers a mount. That needs administrator
  approval, like raw block access.
- KLS routes every path syscall under `/mnt/<label>` to it: open, stat,
  getdents64, read, write, mkdir, unlink, rename, truncate, statfs.
- Each call becomes a request in a small kernel ring. The caller parks
  restartably, the same way `kld_dri` parks callers for the DRM container,
  and the server answers with `lkl_sys_*` calls. Data crosses through a kernel
  bounce, so neither side maps the other's memory.
- The file manager already lists every directory under `/mnt` and `/media` as
  a drive, so the ring-3 file manager and busybox see the mount with no UI
  change.

Why not the alternatives:

- **9p:** Kurono only has the 9p server for guests. A client needs fid/walk
  state in the kernel as well as the same parked-caller ring, so it is more
  code for nothing extra.
- **FUSE:** an inode-based protocol with about 40 opcodes, plus libfuse. It
  would let unmodified FUSE file systems run (ntfs-3g, sshfs). It can come
  later on the same ring.
- **Path-based:** maps one to one onto `lkl_sys_open/read/getdents64`, and
  LKL's dentry cache makes path lookups cheap. A Kurono-side fd is just
  (mount, path, offset).

Rules:

- Partitions are found by GPT type and label (the installer's partition scan).
- Mounts are read-only by default. Read-write is an explicit choice.
- Never the KURONO partition (the DiskLog window).
- Never a Linux partition that My Linux runs, or that its protect ranges cover.
- For a read-write NTFS mount, `klkl` refuses a volume whose `hiberfil.sys`
  starts with `hibr`/`wake` (Windows Fast Startup or hibernation). ntfs3
  itself refuses a dirty volume and a `$LogFile` that needs replay.
