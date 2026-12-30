# lwext4 (vendored)

Kurono's second ext4 implementation, used for **jbd2 journal replay only**.
`src/linux/ext4.cpp` (the VFS driver) still does every read/write; it has no
journal replay, so before a writable mount of a filesystem whose journal is
dirty (`s_state` says unclean, or `s_feature_incompat` has RECOVER) the mount
path hands the partition to this library, replays the journal, and re-reads the
superblock. If replay fails, or the filesystem has no journal, the mount stays
read-only exactly as before. `kurono.ext4.noreplay=1` restores the old
behaviour.

## Upstream

- Repository: https://github.com/antimatter-studios/lwext4
- Pinned commit: see `UPSTREAM_COMMIT` (00edab4, tag v1.1.3, 2026-11-21)
- Lineage: gkostka/lwext4. The previous pin was gkostka b2d8fe02 (2026-11-21,
  the 1.0.1 line); this fork carries every fix gkostka's tree has since
  received plus ~50 of its own (see "Why this fork" below).

Only `include/` and `src/*.c` are vendored. `blockdev/` (host file, Windows and
BSD backends), `examples/`, `tests/`, `fs_test/`, `cmake/`, `ports/`,
`platforms/` and the build files are not (the kernel supplies its own block
device glue).

## Licences

Every file keeps its copyright and licence header. lwext4 is BSD-3-Clause
except two files that are GPL-2.0-or-later:

| part | licence |
| --- | --- |
| `src/*.c`, `include/**.h` (most) | BSD-3-Clause (`licenses/BSD-3-Clause-lwext4.txt`) |
| `src/ext4_extent.c`, `src/ext4_xattr.c` | GPL-2.0-or-later (`LICENSE`) |
| `include/misc/tree.h` | BSD-2-Clause (Niels Provos / NetBSD) |
| `src/ext4_crc32.c` | BSD (FreeBSD) |

All are compatible with Kurono's GPL-2.0. See `THIRD_PARTY_NOTICES.md`.

## Local changes (not upstream)

None. The tree is exactly the fork's `include/` + `src/*.c` at the pinned
commit.

The `metadata_csum_seed` support that used to be a local patch is in the fork
natively (`EXT4_FINCOM_CSUM_SEED` 0x2000, `ext4_sb_csum_seed()` in
`src/ext4_super.c`), so the local diff against upstream is gone. That is what
makes Debian 13 / mke2fs 1.47 default images mountable.

## Why this fork

`antimatter-studios/lwext4` (v1.1.3, HEAD 00edab4, 2026-11-21) is the
maintained continuation of the gkostka tree. It has **no thread-safety or
locking changes** - lwext4 is still a single-threaded library, so Kurono's
one-big-lock bridge is still required. What it does have, over the previous
b2d8fe02 pin, is a long series of journal and corruption fixes, all of which
matter for a "never corrupt another OS's filesystem" replay path:

- journal: refuse a replay tag for block 0 with 1 KiB blocks; revoke blocks
  whose count exceeds the block; drop every clean buffer before writing the
  journal; an aborted transaction puts back the committed blocks it freed; a
  failed commit leaves the journal in its error state and a failed replay does
  not mark it empty; `ext4_journal_stop` keeps an unwritable session open for
  the next mount to replay (fork #167); transaction size checks
- orphan inodes: release `s_last_orphan` at a read-write mount, and again
  after a replay (fork #128) - a crashed Linux install leaves these behind,
  and before this fork they were never cleaned
- unaligned block group descriptors (fork #227)
- htree split/reuse checks, directory-hole iteration, truncated/damaged inode
  bounds, `ext4_fwrite` appends
- `ext4_inode_copy()`: copy only the on-disk i-node size (fork #179)
- unmount: only a mounted mount point unmounts (fork #181), and a superblock
  that cannot be written leaves the mount point live instead of half-freed

## Build

See `../lwext4_port/include/` (minimal freestanding `string.h`, `stdlib.h`,
`inttypes.h`, `stdio.h`, `errno.h`) and the `LWEXT4_*` block in `src/Makefile`:
C99, `-ffreestanding`, user allocator redirected to `KernelHeap`, debug output
and asserts off. `src/third_party/lwext4_port/lwext4_port.cpp` is the C++
bridge (allocator, `strcmp`/`qsort`, block device over the ext4 byte callbacks,
one global lock, `ReplayJournal`).

Two v1.1.3 additions the bridge handles:

- the block device iface has new `lb_bbuf`/`lb_bsize` fields (a writable
  zero-fill scratch buffer the library allocates and frees itself). The bridge
  `memset`s the whole struct, which is all that is needed.
- `CONFIG_EXT4_CLOCK` (on by default): the library timestamps what it writes.
  The bridge installs `ext4_clock_setup(lw_now_utc)` before mounting, so a
  filesystem replayed at mount gets the kernel's real time instead of 1970.
- `ext4_umount()` can now fail and leave the mount point live (it could not
  write the superblock). The bridge then sets `g_wedged` and never frees its
  buffer or unregisters the device under it; later replays report failure and
  the driver stays read-only.

## Features

`orphan_file` is a **compatible** feature (`s_feature_compat` bit 12,
0x1000), not an incompatible one: no support is needed to mount such a
filesystem, and lwext4 mounts and writes one cleanly. (The earlier notes said
"orphan_file, incompat 0x10000 ... refused by lwext4"; both the name and the
class were wrong, and the old host harness disabled the feature for nothing.
It is now tested on, since it is a mke2fs 1.47 default and therefore what a
real Debian 13 image carries.)

The bit at 0x10000 is `orphan_present`, and it is **ro_compat**, not
incompat. It is not in lwext4's supported ro_compat set, so a filesystem
carrying it mounts read-only rather than being refused (mke2fs does not set it
by default). `metadata_csum`, `metadata_csum_seed`, `64bit`, `large_dir` and
`flex_bg` are supported.
