# Kurono data volume: moving to a data partition

Kurono keeps your files on an ext4 partition named `KURONO-DATA` next to the
`KURONO` FAT32 boot partition. A fresh install from **Kurono Setup** makes it
automatically, on real disks too, with no boot flag. A `DATAFS.CFG` file in the
`KURONO` root records which partition holds the files (`part=`) and that it is
ready (`state=ready`); every later boot follows that record, whatever flags are
given. No flag can make a machine boot with an empty home.

An install that already used `KURONO.KFS` is not moved unasked. Settings >
Storage offers the move; it writes `DATAFS.CFG` (`state=wanted`) and restarts,
then copies the files, keeps the old store as `KURONO.OLD`, and writes `ready`.

## What needs you (the short version)

1. Back up first (below).
2. Boot **Kurono Setup** from the USB stick or ISO and install. On the layout
   page check the sizes; watch that the message names what will be erased.
3. On a reinstall, read the tick box: it says whether your files on KURONO-DATA stay.
4. Complete the first-boot setup (region, keyboard, account, ...).
5. Use Kurono. On an existing `KURONO.KFS` machine, open Settings > Storage and
   press **Move to a data partition** when you want the move.

Everything else here is what the screens say and how to undo things.

## What to back up first

Other systems' partitions (Windows, Debian, their EFI partitions, swap, recovery)
are never written by Kurono: the other-systems table refuses every write to them,
guard on or off, and a fresh install only adds or reuses `KURONO` and
`KURONO-DATA` in free space. Back up what is Kurono's and what you cannot
re-download:

- The GPT partition table from Debian:
  `sudo sgdisk --backup=/root/nvme0n1-gpt-before.bin /dev/nvme0n1`.
- The `KURONO` partition: `DATAFS.CFG`, `KURONO.KFS` or `KURONO.OLD`,
  `KFLAGS.TXT`, `KBOOT.CFG`, `SETUP.CFG`, `EFI/`, the pack files and configs.
  From Debian mount it read-only (`mount -o ro /dev/nvme0n1pK /mnt/kurono`) and
  copy them to `/root`.
- Your files on `KURONO-DATA`. From Kurono, Settings > Backup to a USB disk is
  the easy copy; from Debian you can mount the ext4 partition read-only
  (`mount -o ro /dev/nvme0n1pN /mnt/data`) and copy `/mnt/data/home/user` (and
  `/apps`, `/opt`, `/root` if you use them).

## Fresh install with Kurono Setup

Use the stick or the ISO's **Kurono Setup** entry. No DataFS flag is needed; do
not add one.

The layout page shows the disk bar and, below it:

- **Size of Kurono** (- / +, Use all free space): the FAT32 boot and system
  partition; default max(1 GiB, 2 x the files copied + 256 MiB).
- **Boot files**: own partition only, or also add Kurono to an existing EFI
  partition's boot menu (only `EFI/KURONO` and one boot entry are added there).
- **Size of KURONO-DATA** (- / +, Use all free space): the ext4 data partition;
  default all remaining free space after KURONO. It needs at least 64 MB. The page
  says that it lives there and that this install formats KURONO-DATA as ext4.

The installer creates the GPT entry `KURONO-DATA` (Linux filesystem), formats it
with Kurono's mkfs, makes the skeleton folders (`home root apps opt etc var srv`)
and writes `DATAFS.CFG` ready with the partition's PARTUUID. There is no
`KURONO.KFS` and no migration on a fresh install. Other partitions on the disk
keep their bytes and their GPT entries.

If the disk already holds a Kurono install, the layout page says so and offers
**Install again** (the system is replaced, your files on KURONO-DATA stay) or **Erase and reinstall** (everything goes). The
text and the tick box on the Ready page name what is formatted, with sizes; the button stays disabled
until you tick it.

## What a reinstall erases

- A reinstall formats the `KURONO` partition: the system, its boot files, logs, and `KURONO.OLD` or a
  Linux disk file (`ALPINE.IMG`, `DEBIAN.IMG`) if they are there. Copy `KURONO.OLD` out first if you want it.
- `KURONO-DATA` with your files, accounts, settings and apps **stays**; the new system uses it and you
  sign in with the same account. The pages say so ("Replace the Kurono system, keep my files"). If the pages say
  "format KURONO-DATA" instead, everything on it goes: that is the case for an old `KURONO.KFS` install
  (the partition is split in two), an install that was cut off while it made the partition, and a move
  that had not finished.
- To begin with an empty home, delete `KURONO-DATA` from Debian or Windows first; the setup then makes a new one.
- Every other partition stays byte-for-byte as it was; its GPT entry is unchanged.
- An install that is cut off by a power loss can simply be started again. If the page says that the
  partition table is damaged, press **Repair**, check that the list shows your partitions, and go on.

## An existing install: the move from KURONO.KFS

An install that still keeps its files in `KURONO.KFS` does so on every boot, with no flag. Settings > Storage shows **Your files** and the button **Move to a data partition** (**Move and restart**). Pressing it asks for approval (an administrator account gets the administrator consent prompt; a standard account must enter an administrator password), writes `DATAFS.CFG` `state=wanted`, and restarts. The next start creates `KURONO-DATA` in free space on the same disk, formats it, copies all persisted folders, verifies every file, makes the copy durable, writes `state=ready`, and renames `KURONO.KFS` to `KURONO.OLD`. The old store is kept; nothing is copied back.

If the move cannot finish (not enough room, a cut in the middle, a write
failure) that session keeps using `KURONO.KFS`, saves there, and says so on the
screen. The next start tries again; files changed or deleted meanwhile come out
right. Restoring an old backup that holds `KURONO.KFS` onto an ext4 install
writes `state=migrating` with `restored=1`: the next start merges the old files
in without deleting newer files already on KURONO-DATA, and `restored=1` is
dropped once `state=ready` is written. When a name is a file here and a folder
(or link) in the backup, or the reverse, this install's item is kept aside as
`NAME.before-restore` (then `-2`, ...) and the backup's kind is copied; the
restore plan says "Files in the backup replace files with the same name. Files
that are only here stay."

## When the volume needs a check

If Kurono cannot mount `KURONO-DATA` for writing (for example its journal
superblock is damaged), it does **not** start with an empty home and does not
fall back to `KURONO.KFS`:

- Your files are served **read-only**; every write fails.
- The desktop shows the notice **Nothing is saved in this session**: files can be
  read, nothing is saved, the newest changes may be missing, and Recovery can
  repair the disk.
- A prompt titled **The data volume needs a check** says files are read-only,
  the newest changes may be missing, nothing is saved, and Recovery can repair
  it. **Deny** has the focus when it appears, so Enter alone puts the repair off
  (the first second of typing is ignored); Tab or the arrow keys move to
  Approve and Enter presses the focused button. Esc always denies.
- If the journal replay in RAM fails after a crash, the half-applied RAM copy is
  thrown away, RECOVER is cleared only in the RAM superblock copy, and the disk
  is mounted read-only without writing a byte to KURONO-DATA. If even that mount
  fails, the notice says the storage cannot be read, not that the files can.

In Recovery choose **Check the data volume**. It runs `e2fsck -fn` first (read
only). Then choose **Run a repair**; after reading the warning pick **Repair
now**. It writes only after that confirmation. Choose **Continue to Kurono** or
**Restart** when done. A healthy volume mounts read-write again; a plain restart
without the repair shows the same notice.

For a read-only mount that cannot even be read, Recovery > Check the data volume
offers **Mount read-only** so you can copy files out in the Command prompt.

## Going back

`kurono.datafs=kfs` is only a way out for a fresh store or a fresh install: in
Kurono Setup it selects the old `KURONO.KFS` layout, and on a disk with no
`DATAFS.CFG` it serves the old store. It does **not** switch a ready ext4
install back, and an ext4 store that cannot be mounted is served read-only,
never silently replaced. Settings does not offer a move back.

If you really must return to the old store:

1. Back up your files from `KURONO-DATA` first; anything changed there after the
   move is not in `KURONO.OLD`.
2. From Debian, on the `KURONO` partition move `DATAFS.CFG` out (keep it
   somewhere safe) and rename `KURONO.OLD` to `KURONO.KFS`. Both steps are
   needed: the record gone and the old store present. `KURONO-DATA` is left
   untouched; a later fresh install can reuse it.
3. Boot and check. Keep the saved `DATAFS.CFG` if you may want the ext4 store
   back.

## Words and logs you can check

- `[datafs] mode=kfs (KVFS + KURONO.KFS as before)` when the old store serves.
- `[datafs] Active: the mount table serves the volume` when ext4 serves.
- `[datafs] kurono.datafs=kfs ignored: DATAFS.CFG says the files are on
  KURONO-DATA` if that flag is given on a ready disk.
- `[datafs] migrate ok ...` and `KURONO.KFS put aside as KURONO.OLD` at the end
  of the move.
- `[datafs] serving KURONO-DATA READ-ONLY ... NOTHING IS SAVED THIS BOOT` when
  the volume needs a check.
- `e2fsck -fn` on `KURONO-DATA` from Debian must report clean (exit code 0);
  `fsck.fat -n` checks the `KURONO` partition.
