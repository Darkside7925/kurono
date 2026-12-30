# ext4 multicore lock design

The driver is in `src/linux/ext4.cpp` and `src/linux/ext4.h`.

This document is the lock plan. It says what each lock protects, the order the locks are
taken in, and which locks every operation holds. It also lists what is deliberately not done,
so that a chosen trade-off is not undone by accident, and how the design is tested without a
real disk.

Reading guide: the current driver (branch `ext4`) is correct and e2fsck
clean with ONE writer at a time. Nearly everything below exists to keep that
guarantee while letting independent writers (and every reader) run at once. If
a rule here conflicts with the code, the code is wrong until this file is
updated with a reason.

---

## 0. What exists today (the starting point)

- **Readers are already lock-free and parallel.** `Read`/`ReadFd`/`PReadFd`/
  `PathWalk`/`Stat*/ListDir*` take no lock across a device read; they snapshot
  the shared inode entry under a short spinlock (`g_ext4_lock`, rank 6b) and
  revalidate a generation counter + the mount epoch afterwards. Concurrent
  readers already scale with cpus. Nothing in this plan touches that property;
  it must be *preserved*.
- **Writers are serialized by one global token** (`g_e4_tok_owner`, rank
  "ext4tok", `Ext4::WriterBegin/End`). Every metadata mutator holds it across
  all of its device I/O. It is recursive per task, an owner never yields, and a
  waiter pause-spins. So at most one writer touches the filesystem at a time,
  no matter which inodes or block groups it uses. **This single token is the
  bottleneck.**
- Spinlocks in the driver are short and never held across device I/O:
  `g_ext4_fd_lock` (5b: fd slots + shared-inode bookkeeping), `g_ext4_lock`
  (6b: shared inode *content* + generation), `g_ext4_bcache_lock` (leaf: the
  read-through metadata caches). They stay. No new spinlock is ever held across
  a device read or write, because the block layer waits for its completion in a
  long busy spin under the device's own queue lock; holding an fs lock across
  that would serialize unrelated cpus behind the disk, which is the opposite of
  the goal.
- Serialization today also comes from the *syscall* layer, not just the driver:
  the data write path (`WriteFd`) is off-kls, but the **namespace** syscalls
  (mkdir/create/unlink/rmdir/rename) still run under `kls`. So two threads that
  only *write to already-open files* are limited solely by the ext4 token; two
  threads that *create/rename/delete* are still serialized by kls before they
  even reach the driver. This plan removes the ext4 token as a bottleneck and
  makes the driver safe for concurrent namespace ops; lifting the namespace
  syscalls off kls is a separate, tracked step (section 6) with its own test.

---

## 1. Goal and invariants

Goal: N cpus doing **independent** work (different files, different directories,
different block groups) proceed in parallel; work that genuinely conflicts is
serialized narrowly (one inode, one block group, one directory) instead of
globally. Readers never wait for a writer of an unrelated object.

Hard invariants (each one is why the driver is e2fsck-clean today, and they
survive unchanged):

1. **Bytes before linkage.** A freshly allocated data or metadata block is written with its
   final contents before the pointer, extent or dirent that makes it reachable is stored. A
   lock-free reader that finds a new pointer always reads complete data. This is already true
   in `WriteInodeData`.
2. **One publisher per inode image.** A read-modify-write of an inode is done on a private
   copy. The copy is published to the shared cache entry in one short section, under
   `g_ext4_fd_lock` and then `g_ext4_lock` (5b, then 6b), together with the generation bump.
   Readers see either the whole old image or the whole new one, never a half-linked map.
   Exactly one writer changes a given inode's image at a time (the per-inode lock, section 3).
3. **Allocation is single-writer per block group.** A block or inode bitmap, and the group's
   descriptor counters, have exactly one writer at a time (the per-group lock, section 4).
4. **No lock across device I/O.** Spinlocks cover copies and counters only. The per-inode and
   per-group locks are *sleeping* locks (owner word, section 2), because their holders do I/O.
   That is allowed and intended. A spinlock is never held across I/O.
5. **Metadata checksums are recomputed on every metadata write.** The csum helpers are called
   by the same writers.
6. **Crash consistency order** (write-back, no journal yet): data, then free-space bitmaps and
   descriptors, then the inode image, then the directory block that names it. The current code
   already uses this order, and `e2fsck` accepts it after a clean unmount.

### 1.1 THE NEW HAZARD the first draft missed: sub-sector metadata writes

The block layer (`BlockDev::WriteBytes`) is a **read-modify-write** for any
write that is not sector-aligned: it reads the straddled 512-byte sectors,
patches the range, writes them back. Inode records (`inode_size` 128/256, at
arbitrary `inode_table + index*isz` offsets) and group descriptors are NOT
sector aligned.

So two writers touching two **different** inodes that share one 512-byte sector
(the inode table packs 4 x 128 = 2 or 2 x 256 per 512 B sector) each do an
aligned read-modify-write of that sector. Without serialization one's patch is
lost (last writer wins) - a *silent inode corruption* that per-inode locks do
NOT prevent, because they key on the inode, not the sector.

The fix is a **sub-sector metadata lock** (`E4Meta` in section 5): every
`WriteBytes` that is not sector-aligned, and every `WriteBlock` whose block is
smaller than a sector, is wrapped in one sleeping lock. It is taken innermost
(right before the device write) and is the only thing that serializes two
different inodes' images. Aligned block writes (data blocks, whole-block
metadata on >= 512 B block sizes) do not need it and do not take it, so the
common data path stays parallel. This is why per-inode locks alone are NOT
enough and why this lock is part of step (b), not an afterthought.

Two further shared mutable globals are converted in step (b) because two
writers would otherwise clobber them: `g_e4_wb` (the single writer bounce) and
`g_e4_wr_err` (the "why did the last WriteInodeData stop" word). Both become
per-task (a small per-holder slot claimed like the reader pool), since only
writers read/write them and there are exactly as many writers as tasks that
hold an object lock.

---

## 2. The lock primitive: a sleeping owner-word lock

The per-inode and per-group locks are held across device I/O, so they cannot be
spinlocks (invariant 4). They also cannot yield like a mutex, because the kernel
callers may already hold `kls` or be IF-off, and a kls holder must not sleep.
The primitive is the one the existing writer token already uses, generalized
from *one per fs* to *one per object*:

```
struct E4ObjLock {                  // one owner word + diagnostics
    volatile uintptr_t owner;       // 0 = free; else task ptr, or cpu+1 pre-sched
    uint64_t acq, contended, spins; // counters only
};
```

- **acquire**: a CAS that sets `owner` from 0 to `me`. On contention the waiter spins with
  `pause` while it re-reads `owner`. If the waiter runs with interrupts off, it calls
  `SMP::ServicePendingTlbInline()` every 1024 spins, as `WriterBegin` does. A waiter that holds
  `kls` must never sleep, drop kls or block. It only spins, so it waits at most as long as one
  holder's device I/O. That is the same bound the global token has, now scoped to one inode or
  one group.
- **release**: store 0 with release ordering. A release by anyone but the holder is checked as
  in `WriterEnd`. Such a bug would silently corrupt data, so it is logged and ignored, never
  honored.
- **identity**: `me` is `Scheduler::GetCurrentProcess()`, or `cpu+1` when there is no scheduler
  yet, so callers that run before the scheduler still work.
- **recursion**: several helpers nest (for example `Mkdir` calls `DirAddEntry`, which calls
  `WriteInodeData`, which calls `ExtAlloc`). A holder takes its own lock repeatedly. To keep
  `E4ObjLock` a single word, recursion is tracked in a small guard on the caller's side
  (`E4ObjGuard` holds a `bool held_`). The outermost guard acquires, and nested guards do
  nothing. This is safe because a task cannot recurse into an object it does not already hold
  through a *different* path. The lock is always taken at the documented entry point (section
  7), never ad hoc in a leaf helper. `E4Meta` and `E4Sw` are **not** recursive per object. They
  are taken at the leaf (the sector write, the superblock counter bump), so a plain `owner==me`
  re-test makes them recursive whatever the caller's stack looks like.
- **lockcheck**: register each class once. The owner word is the same instrument the token
  uses, so the existing checker sees a hold.

Why not a ticket/queue lock: a queue adds a sleeping wait (forbidden) and needs
allocation. A bounded pause-spin with an I/O-sized bound is exactly what the
driver already relies on for the global token; scoping it to one object only
shortens the wait.

Deadlock freedom rests on one rule: **you never wait on a second object while
holding one**, except in the one documented nested case (section 3.3, directory
+ inode) where the order is fixed by inode number.

---

## 3. Per-inode data lock (`E4InodeLock`)

Protects **one inode's** mutable state and its data mapping:

- `i_size`, `i_blocks`, the extent tree or block map, `i_links_count`, `i_dtime`,
  `i_ctime`/`i_mtime`, the orphan flag path.
- The logical to physical mapping that a writer reads when it decides whether a block is
  mapped. Readers use their lock-free snapshot.

Taken by: `WriteFd`, `Write`, `wr_bounced`, `WriteInodeData`, `ExtentInsert`,
`ExtentSplitLeaf` (all data-path writes), `TruncateFd`, and the inode-image
mutators `inode_write_back`, `AdjustLinks`, `DropLink`/`ReapInode`, and the
`WriteFile` path. **Keyed by inode number**, N slots (section 4.2), so two
writers on two different files never touch the same lock.

Readers do NOT take it. They take the short `g_ext4_lock` snapshot and
revalidate the generation; a concurrent writer of the same file is a legal read
race (a read returns a prefix that was consistent with the snapshot it took),
exactly as today.

What it buys: two threads appending to two different files, or two threads
`WriteFd`-ing two different files, run their allocation + extent-insert + inode
write-back in parallel (subject to the group locks in section 4, which they may
or may not share).

### 3.1 There is exactly one place that decides "is this logical block mapped"

`ExtentLogicalToPhysical` and `BlockMapLogical` do the lookup. Under the per-inode lock a
writer can call one, see that a block is unmapped, allocate it and link it in. No other writer
can map the same block meanwhile, because that writer cannot hold this inode's lock. This is
the core of the design: **one writer per inode**.

### 3.2 The inode-image write is the publish point

`WriteInodeData` writes the inode image back once at the end, with the size, `i_blocks` and
the map. The caller publishes the shared entry with the generation bump. Both happen while the
per-inode lock is still held, before it is released. A reader that took a snapshot of the old
image keeps reading the old blocks, and that is correct. Blocks are only freed on unlink or
truncate, and those also need this lock, so they cannot interleave.

**Still allocated is not the same as still saying what the old root says, for a block-stored
extent tree.** `ExtentSplitLeaf` does not append a leaf. It rewrites the **old** leaf in place:
its upper half moves to the new leaf and its `eh_entries` drops to the lower half. This happens
before the parent key is added and before the generation bump in `e4_publish`, which runs after
`WriteInodeData` returns.
So a lock-free reader that took its snapshot before the split descends the old root index into
the old leaf. That leaf does not cover the upper half of its logical range any more.
`ExtentLogicalToPhysical` returns 0, and `ReadInodeData` zero-fills a hole inside `i_size`.
That is not a sparse file. It is a stale-map read, and it is the case behind the kernel
ext4test flake `xa record torn` (all zero), about 1 in 20 runs.

The fix: a read whose map lives in blocks (§7) holds `E4INODE(ino)` across the
walk and re-snapshots under it, so the tree cannot be split underneath it. A
fully inline depth-0 tree is never rewritten in place (`ExtentInsert` copies it
into a block), so that common case stays lock-free. The generation revalidation
in `rd_fd` cannot substitute for the lock: the split lands before the bump.

### 3.3 Directory + inode: the one nested case

`CreateFileAt`, `Mkdir`, `DirAddEntry`, `Unlink`, `Rmdir`, `Rename` mutate a
**directory's** block(s) and an **inode's** counters. Two writers on the same
directory must serialize on the directory (its entries are a shared array); the
inode they allocate belongs to that operation alone. Rule:

- Lock the **directory inode** first. It is the contended object: two mkdirs in one directory
  conflict, two mkdirs in different directories do not.
- The new or target **inode** is locked second, and only if it already exists and is shared
  (e.g. rename-over, unlink-while-open, `Rmdir`'s dir). For a fresh `CreateFileAt` or `Mkdir`
  the new inode cannot be reached by anyone yet, so it needs no lock until it is linked.
- **Rename across two directories** must take both directory locks. To avoid a deadlock when two
  renames cross (A to B and B to A), the two directory locks are taken in inode-number order,
  lower inode first. This is the only place two objects are held at once.

If locking the second directory's lock ever has to wait, we already hold the
first; because the order is total (inode number), no cycle is possible.

### 3.4 Allocation must not run "under the per-inode lock turning into a group lock stair"

A data write needs (a) this inode's lock and (b) possibly several group locks
to reserve blocks. It takes the group lock **inside** the per-inode lock, one
group at a time, and **releases the group lock before linking** (the link only
touches this inode, already held). So the hold pattern is
`inode -> group -> (release group) -> inode`, never `group -> inode`. This is
the order in section 5 (`E4INODE` above `E4GROUP`).

---

## 4. Allocation: per-block-group lock (`E4GroupLock`)

### 4.1 What it protects

Per block group g:

- the **block bitmap** (`bg_block_bitmap`) and the **inode bitmap** (`bg_inode_bitmap`), which
  are read-modify-written bit by bit;
- the **group descriptor counters** `bg_free_blocks_count`, `bg_free_inodes_count`,
  `bg_used_dirs_count`, `bg_flags` (clearing `BLOCK_UNINIT`), `bg_itable_unused`;
- the descriptor's **checksum** (recomputed on write).

Taken by: `AllocBlock`, `AllocBlockRun`, `AllocInode`, `FreeBlock`,
`FreeInode`, `FreeInodeBlocks`/`FreerFlush`, `AdjustUsedDirs`. One lock per
group; writers allocating in different groups never wait on each other. This is
**the biggest single win** and the first thing to implement (section 8, step a).

**The lock must cover every group the call actually touches, not the hint.**
`AllocBlock`/`AllocBlockRun`/`AllocInode` scan forward from `hint_group` to the
first group with a free bit; the group they mutate is found only mid-scan. They
therefore take the group guard **inside** the scan, on the chosen group, not
once at entry on the hint group. `FreeBlock`/`FreeInode` compute their group up
front and take it once.

### 4.2 The superblock counters (`s_free_blocks_count`, `s_free_inodes_count`)

An alloc/free bumps the in-memory counters under the short sleeping `E4Sw`
lock. The whole-superblock write is **deferred** (the "counter cache"): writing
a 1 KiB superblock per allocation was the largest remaining metadata write
amplification. The block is written once by `SbFlush()` at the end of the
outermost mutator (`E4JbdTxGuard` destructor, in both journal modes), at
`Sync`/`Fsync`, and at `Unmount`; `WriteSb()` itself clears the flag (it always
writes the current counts).

Why the superblock count may lag but the **group-descriptor** count may not:
- e2fsck recomputes `s_free_blocks_count`/`s_free_inodes_count`; a stale value
  prints "Free blocks count wrong (..., counted=...)" and **exits 0**, so it
  never fails the `e2fsck -fn` gate. (Verified on e2fsprogs 1.47.2, with and
  without metadata_csum.)
- a stale `bg_free_blocks_count`/`bg_free_inodes_count` is a **hard error**
  ("Free blocks count wrong for group #N", exit 4). No write ordering makes the
  descriptor crash-atomic with its bitmap, so the descriptor is never deferred in
  the write-back path; it is deferred only *inside* the jbd2 transaction (§6.4),
  where it commits atomically with the bitmap.

Benefit (`tools/ext4host perf`, 512 x 512 B creates): 1024 B writes 3089 -> 2570,
total writes 5150 -> 4631 - one fewer superblock write per file.

Order: `E4INODE -> E4GROUP -> E4SW` (a group mutation bumps the sb count while
it holds the group lock; a writer takes inode, then group, then sb).

### 4.3 Number of slots for per-inode locks

`EXT4_ICACHE_MAX` is 64 shared inode entries, which is the natural bound on inodes a writer can
name at once. The per-inode locks are a **stripe array** of `EXT4_INODE_LOCK_SLOTS` (start: 64)
owner words, keyed by `ino % SLOTS`. Two different inodes can share a stripe, which is a false
conflict, but two writers on the same inode always share one (correct). With 64 slots and
realistic concurrency (a few writers per cpu), collisions are rare. This is a deliberate trade:
fixed static storage, no allocation, no hash table to grow, and a bound that is easy to see.
The group locks are exactly `groups_count` (their own array, sized to the mount).
`groups_count` is small in practice but can be large, see 4.4.

### 4.4 Static storage, no allocation in the lock path

Per-inode stripes: fixed `EXT4_INODE_LOCK_SLOTS` owner-words in `.bss`.
Per-group: an array sized by `groups_count` at mount (allocated at mount, freed
at unmount, when no writer can see it). A 256 MB test volume has ~32 groups at
1 KiB blocks / ~8 at 4 KiB; a real 1 TB volume has ~32k groups (4 KiB) which
would be 32k x 24 B = 768 KiB - acceptable, but a volume with more groups than
`E4_GROUP_LOCKS_MAX` falls back to the global token (correct, just not scaled).
A stripe over groups is the fallback if that ever bites.

---

## 5. Lock order (additions to `src/linux/LOCK_ORDER.md`)

New ranks, placed so the driver's existing inner spinlocks keep working as
*innermost* (they are short and never span I/O):

```
 1   kls_lock
 1b  ext4 writer token            (the transition safety net — see §8)
 2   proc_lock
 3   mm_lock
 4   rext/shm/net
 5b  g_ext4_fd_lock        RANK_EXT4FD   (unchanged)
 5c0 E4NS              RANK_EXT4NS   sleeping RW: namespace structure (rmdir/rename exclusive)
 5c  E4DIR             RANK_EXT4DIR  sleeping: a directory's entry array (own stripe array)
 5d  E4INODE          RANK_EXT4INO   sleeping: one inode's data map/size (striped)
 5e  E4GROUP          RANK_EXT4GRP   sleeping: one block group's bitmaps+descriptor
 5f  E4SW             RANK_EXT4SW    sleeping: superblock counters + WriteSb
 5g  E4META           RANK_EXT4MET   sleeping: sub-sector metadata RMW (sector RMW)
 6   g_vfs_lock          RANK_VFS      (unchanged)
 6b  g_ext4_lock         RANK_EXT4     (unchanged: inode snapshot/publish)
 7+  futex / sig / sched / tree / leaf (unchanged)
```

Rules:

- Lower rank is taken first. `E4NS`, then `E4DIR`, then `E4INODE`, then `E4GROUP`,
  then `E4SW`, then `E4META`.
- The **only** equal-rank nesting is two `E4DIR` locks in `Rename`, ordered by the
  lock's **slot index** (not inode number: the array is striped, so ino order is not
  a total order on the locks; see §8 step c). Two `E4GROUP` locks are never held at
  once. Two `E4INODE` locks are never held at once except through the `Rename` dir
  rule. `E4DIR` lives in its own stripe array, separate from `E4INODE`, so DIR to INO
  is a strict rank edge and can never be reversed.
- `E4META` is taken last, right around the unaligned device write, from inside
  `WriteBytes`/`WriteBlock`. Everything above it may hold it; it holds nothing but
  spins on its own owner word.
- The sleeping locks are taken with `kls` or nothing held (never under
  `proc/mm/5b/6b/g_vfs` or any spinlock). A holder may take 5b/6b (the publish) and
  the bcache leaf lock (the caches) while holding one of them. Those are below in
  rank (5b=5 < 5c, 6b=7? no). The rule that applies in the real driver is this: a
  sleeping-lock holder takes no spinlock above its rank while it is held across I/O.
  So a data write does this: (1) take `E4INODE`; (2) do all I/O with no spinlock;
  (3) at the very end release `E4INODE`, then publish under 5b, then 6b. The inode
  image is written to disk inside the lock (I/O), but the *shared-entry publish*
  happens after release, using the copy the writer already has. `DirAddEntry`-style
  publish likewise moves after the directory lock is dropped.
  The existing code takes `g_ext4_fd_lock` (5b) inside e.g. `ic_acquire` while the
  token is held. The token is rank 1b, above 5b, so that is the legal direction:
  `1b` then `5b`. The new locks are all below 5b in the table for bookkeeping, but
  they are conceptually siblings of the token. The rule that is actually enforced is
  the one above: no spinlock is taken while a sleeping object lock is held across
  I/O. The publish (5b, then 6b) is done after release.
- A waiter may hold `kls`. It pause-spins only and never sleeps or yields, the same
  contract the writer token has today, because namespace syscalls still hold kls
  until section 6.

---

## 6. Journal (deliberately last; crash consistency first)

The current driver is **write-back, no journal**: it writes metadata in a safe
order and `e2fsck -fn` is clean after a clean unmount. The dirty-journal case is
handled by *replaying* the on-disk jbd2 journal with vendored lwext4 at mount
(`LwExt4::ReplayJournal`); the driver does not *create* one.

### 6.1 The in-use marker

Without an in-use marker, the driver leaves `s_state` bit 0 (`VALID_FS`) as it
found it. A crash or a power loss in the middle of a session would then leave the
superblock claiming "clean", and Linux would skip both the journal replay and the
consistency check on a filesystem that may be torn. The §9.4 crash test would have
no signal to assert on.

Now `Mount` clears `VALID_FS` for the whole writable session (superblock written,
then one device flush, so a crash before the flush cannot look clean) and
`Unmount` sets it again and flushes. The order in both places is write-then-
flush: a crash *during* a flush leaves the volume marked in use, never
"clean" while the metadata is still in a device cache. `Unmount` only restores
the bit for a session that cleared it (`g_e4_session_dirty`), so a read-only
mount or a double unmount never writes a stale superblock.

One consequence: our own crash always looks unclean to the next mount. This driver
writes no journal, so the jbd2 log is empty (`start == 0`). Replaying that would
write no blocks and only set `VALID_FS`, which would quietly bless the torn
metadata. So `Mount` probes the journal (`Ext4::JournalEmpty`) before replaying. If
the log is empty, it refuses the writable mount and forces read-only, exactly as the
ext2 case does. Any doubt in the probe (no journal inode, unreadable block, bad
magic) returns false, so another OS's real crash, which always has `start != 0`,
still takes the normal replay path. This was checked both ways in QEMU: a real dirty
jbd2 journal still prints "journal replayed" and mounts read-write, and our own
crash is refused.

The in-use marker is still only a detector, not recovery: after our crash the volume
needs an fsck. The transaction layer below is what turns it into recovery.

### 6.2 What the crash test actually finds, and why the direction is right

`tools/lwext4/test/crashtest.sh` kills QEMU mid-run and classifies e2fsck. Its
first run: 4/4 volumes correctly marked in use, 2/4 metadata `e2fsck`-clean,
2/4 "torn but usable" (a leaked inode bit, or three leaked block bits + two inode
bits), **0/4 hard failures** (no cross-link, no bad checksum, no unreachable
inode). Freeing an inode reaps its blocks *before* it clears the inode bit (so a
crash leaks, never double-frees); allocation goes the other way: the bitmap,
descriptor and superblock are published **first** and the inode/extent image that
references the block **last** (`WriteInodeData` -> `ExtentInsert` ->
`inode_write_back`). That ordering is deliberate and must not be "fixed" by
reordering: bitmap-first can only leak a block or an inode (fsck frees it),
whereas object-first would let a live inode reference a block the bitmap still
says is free, i.e. silent data loss on the next allocation. The leaked bit *is*
the torn allocate-then-publish window, and the transaction layer is what closes
it (the bitmap and the referencing inode must become durable together).

Design for the transaction layer (only once the numeric win in §9 is measured, and
crash consistency for *Kurono-created* writes is wanted):

- **jbd2 style, one running transaction**: a writer that changes metadata attaches
  buffer handles for the blocks it will write to a single running transaction (a
  bounded handle table per transaction), copies the *new* block images into journal
  blocks (write, barrier), and only when quiescent (owner of the "commit" role, one
  at a time) writes the commit record, then checkpoints the real blocks, then frees
  the journal.
- **How concurrent writers join**: exactly one transaction is running. A writer either
  joins it (appends handles; the handle table has a per-transaction cap) or waits for
  the commit when it is full. So many writers may *be in* a transaction. **Commit is
  serialized**, which is the jbd2 contract, and that is fine: commit is one ordered
  burst.
- **Serialization that must remain**: the per-inode and per-group locks above still
  guard the *in-memory* decisions. The transaction layer only changes *when* the
  on-disk image becomes durable. A checkpointer writes a block only after it is no
  longer in the running transaction and the per-object lock that produced it is
  released.
- **Not first**: the journal multiplies the write amplification (every metadata block
  is written twice), and crash consistency comes first. The write-back order plus a
  clean unmount already gives `e2fsck`-clean images for the operations the driver
  supports. The journal becomes worthwhile once the driver writes enough that a torn
  multi-block update is reachable *within* one operation (today each operation
  publishes with one final inode/dirent write).

### 6.3 The engine, and why its on-disk format is the whole battle

The crash test (§6.2) shows the reachable damage is a torn *allocate-then-publish*:
the bitmap, descriptor and superblock of a block group are published before the inode
or extent that references them. That is a multi-block update within one operation, so
the journal has a reason to exist. The write-ahead **engine** (`Ext4::JbdBegin/Stage/
Commit/Close` in `ext4.cpp`) was built first, rather than wiring it into 60 live write
sites in one step. It is the part crash-recovery correctness depends on. The split is
deliberate: the format can be checked on its own (below), and the call sites are the
mechanical part that can follow without re-opening the format.

- **It writes the real jbd2 format**, the one jbd2 and the vendored lwext4 write, so
  recovery is the *existing* `ext4_recover` that `Mount` already calls
  (`LwExt4::ReplayJournal`), with no new recovery code, and my Linux can read it too.
  One running transaction: `Stage` copies the new image of a block into a bounded
  handle table (the write-back buffer; the final block is not touched). `Commit`
  writes descriptor(s), data and the commit record into the journal, flushes (the
  payload must be durable before the commit record is real), then publishes
  `sequence`/`start` in the jbd2 superblock and sets `s_feature_incompat` RECOVER,
  then flushes. Only then does it **checkpoint** the images to their final blocks and
  clear the log (`start=0`, `sequence=next`, RECOVER clear).
- **The commit record is the commit point.** Verified against two independent
  recoverers: a descriptor and data tail with *no* commit record is scanned and
  **refused** (both `lwext4 ext4_recover` and `e2fsck journal_only`). So a crash
  before the commit record leaves the old, consistent state, and a crash after it
  leaves a transaction to replay. That is the whole safety argument, and the test
  asserts it.
- **On-disk format, pinned empirically** (a hand-built transaction first, then the
  engine): journal superblock in logical block 0 of the journal inode, big-endian;
  one transaction at `[start..)`: DESCRIPTOR header plus tags `{blocknr, cksum,
  flags[, uuid]}` (uuid on the first tag of each descriptor, `SAME_UUID` on the rest,
  `LAST_TAG` on the last, `ESCAPE` when a data block's first 4 bytes are the magic),
  one data block per tag, COMMIT header. A Debian 13 journal carries **no checksum
  features**, so `Begin` refuses a journal whose `incompat` has CSUM_V2/V3 rather than
  write a tag a recoverer would reject.
- **Checked end to end** by host phase `jbdlog` (`tools/ext4host`): `full` = clean
  end state (log empty, images checkpointed, `e2fsck -fn` clean); `commit` = crash
  after the commit record, final blocks still old, then **both** recoverers replay the
  images onto them; `noatom` = crash before it (running log, uncommitted descriptor),
  **both** recoverers refuse and the blocks stay old. This is the §9.4 crash test for
  the engine. It runs in seconds, not a QEMU boot.

What remains for step (d): route the live mutators' `WriteBlock`/`WriteSb`/
`inode_write_back` metadata writes through `Stage`, and bracket each outermost mutator
with `JbdBegin`/`JbdCommit`.

### 6.4 The wiring: one user operation == one transaction

The live write path goes through the engine behind `kurono.ext4.journal=1`. The flag
is off by default, and the write-back default stays byte-identical, so the
differential A/B still holds:

- **`E4JbdTxGuard`** at every outermost mutator: `CreateFile`, `Mkdir`, `Unlink`,
  `Rmdir`, `Rename`, `WriteFile`, `Write`/`WriteFd`, `TruncateFd`, and `ReapInode`
  (which a reader's deferred free reaches with no transaction open). It is the
  **outermost** lock of a mutator, owner-recursive, so a nested entry (`CreateFileAt`
  from `CreateFile`, `inode_write_back` from `WriteInodeData`) joins the open
  transaction and never waits. A mutator that writes nothing never opens one.
- **`MetaWriteBytes`** is the staging chokepoint. `WriteBlock`, `WriteGd`,
  `inode_write_back`, and `WriteInodeData`'s inode image, indirect blocks and pointer
  words all go through it. Inside a transaction the block's new image replaces the
  transaction's staged copy (`e4jbd_stage`, newest image wins for a block written
  twice). The final block is untouched until the commit checkpoints it. Outside a
  transaction it is a plain `WriteBytes`.
- **The superblock (offset 1024) and block 0 are deliberately not journalled.** The
  engine writes its own RECOVER and clean-log flags into the superblock (`JbdCommit`).
  A staged copy could clear them, and jbd2 never carries block 0. Its free counters
  are the deferred "counter cache" of §4.2: the engine's own `WriteSb` at commit
  flushes them, and a stale value is e2fsck-tolerated. **RECOVER is set (and flushed)
  before the checkpoint writes any final block**, and it is cleared only after the
  checkpoint completes (and at `JbdClose`). Without that order, a power cut in the
  middle of a checkpoint leaves a committed transaction that cannot be replayed
  ("needs_recovery flag is clear, but journal has data", e2fsck rc 4). This is the
  order §6.3 already specified.
- **The overlay** (`e4jbd_overlay_read`, checked at the top of `ReadBytes`) returns a
  staged block, so a read-modify-write inside the operation (bitmap read, set a bit,
  write back) sees its own pending change. With the journal on, the metadata read
  caches are bypassed (`e4_bypass_cache`), so a concurrent reader never gets a
  pre-commit copy.
- **On the outermost release** the transaction commits (`JbdCommit(true)`:
  descriptor(s), data and commit record into the real journal, barrier, then
  checkpoint the staged images and end the log clean). Commit is serialized by the
  single owner word, which is the jbd2 contract: one running transaction and a
  serialized commit. The consequence is this. With the journal on, the outermost
  mutators serialize on that word, so the multicore throughput of §9 is a
  write-back-mode number. Concurrent joining of one transaction by many writers
  (jbd2's real model, keeping commit serialized but the staging parallel) is the next
  step, and it is not done here.

**Proof** (host phases `journal` and `journalatom` in `tools/ext4host/run.sh`):
`journal` runs the whole op log with the journal on and asserts a clean end state, an
empty log (`start 0`), the journal **sequence advancing** (a silent write-back fallback
would not move it), and `e2fsck -fn` clean. A differential over the same `ops` log
leaves a byte-identical tree to write-back mode, both e2fsck-clean.
`journalatom` uses `kurono.ext4.jbdstop=1` (for tests only), so the first live
transaction (a real `Mkdir`) commits without checkpointing and the process `_exit`s.
`/ja` is still absent and `Journal start != 0`. Then both real recoverers, `lwext4
ext4_recover` (this driver's own mount path) and `e2fsck -E journal_only`, replay it,
`/ja` appears, and both leave e2fsck clean. That is the §9.4 acceptance for the
wiring: a Kurono-created operation, not the engine in isolation, is recovered after a
crash.

The design constraint that made this safe: the engine only changes *when* an image
becomes durable, so the per-object locks above still own every in-memory decision
(the checkpointer writes a block only once its transaction is committed and the
lock that produced it is released).

### 6.5 Concurrent joiners: the contract, before the code

The guard makes an operation the *owner* of the one running transaction, so outermost
mutators serialize on that owner word. That is correct and tested, but it gives up
§9's multicore throughput with the journal on. The real jbd2 model lets many writers
**join** one running transaction concurrently and serializes only the **commit**. This
section fixes the contract, so the change is mechanical and each piece can be checked
on its own. It is not implemented yet:

- **Joining is appending to a shared, concurrently-written handle table.** Today
  `h[]`/`n` are mutated only by the owner, under `g_e4_bcache_lock`. A joiner must
  append and update (newest image wins) as a *second* writer: the table lock
  (`g_e4_bcache_lock`) already serializes it, so the store path is fine; what is
  missing is that a joiner may also *find an existing entry for the same lba* and
  overwrite it. That is the "write twice in one transaction" case across owners, and
  the rule stays: **newest image wins**, one entry per lba, never two entries for a
  block (a recoverer replays tags in order; two tags for one lba is legal but wastes
  a journal block, so dedup is a space optimisation, not a correctness one).
- **What must remain serialized, and why.** Only *commit*: the descriptor/data/commit
  records, the journal superblock `sequence`/`start` publish and the checkpoint are
  one ordered burst against one `g_e4_jbd` (single `last` cursor, single `next_seq`).
  Two committers would interleave the cursor. So commit takes a commit lock; joining
  does not. Commit must also be gated on **no joiner being mid-stage**: a joiner that
  appended a handle the committer has not yet described would be lost. The gate is a
  joiner count (atomic, incremented before the first stage of a join, decremented
  after its last); the committer drains it (spins briefly, joiners never block on the
  committer) before it snapshots `n`.
- **Commit point vs. checkpoint.** The commit record (once written) makes every
  staged handle durable-in-log at once, so a crash mid-join either replays all joined
  operations or none - which is correct for a *shared* transaction (they are already
  one atomic unit on disk; the per-operation atomicity of §9 is a stronger property
  than jbd2 gives and we keep it by committing per outermost operation today).
  Entering shared mode trades per-operation atomicity for throughput: a crash then
  replays a batch. That trade is the explicit decision this section records; the
  default stays per-operation.
- **The overlay is unchanged and is why joiners are safe for readers.** A staged
  block is the fs's logical current image regardless of which joiner staged it, so
  `e4jbd_overlay_read` already serves every reader. A joiner's read-modify-write
  (bitmap load, set bit, stage) must see handles staged by *other* joiners for the
  same block; the newest-wins overlay already gives that, and is what makes a shared
  bitmap update sound only because the per-group lock (§4) serializes the group's
  joiners, not because the journal does.
- **Deadlock.** Joiners never take the commit lock while holding an object lock, and
  the committer takes no object lock (it only writes blocks whose lock was released
  when they were staged, per the constraint above). So the rank of the two new locks
  (join count, commit) is *above* every ext4 object lock and *below* nothing ext4
  owns; they must never be taken inside a `WriteInodeData`/`Bitmap` body.
- **Proof plan, unchanged in shape:** host phase `jbdjoin` (N threads join one
  transaction; assert one descriptor chain carries all N, both recoverers replay it,
  e2fsck clean) then the kernel `ext4test` throughput gate under `kurono.ext4.journal=1`
  - which is exactly the gate that was hard to reach - and finally
  `tools/lwext4/test/crashtest.sh` under the journal to show the leaked-bit rate
  drop toward 0 (§6.2's acceptance test).

---

## 7. Per-operation hold table

`S` = sleeping lock, `s` = short spinlock. "I/O" = a device read/write.

| operation | holds | I/O under the sleeping lock |
| --- | --- | --- |
| `Read`/`ReadFd`/`PReadFd`/`rd_fd` | 5b (pin/offset), 6b (snapshot), no sleeping lock - EXCEPT a **block-stored** extent tree (depth ≥ 1), which also holds `E4INODE(ino)` across the walk (see §3.2) | none for an inline tree; an `E4INODE`-guarded read does device I/O under it (a rare, already-serialized case) |
| `Stat*`/`ListDir*`/`PathWalk` | bcache leaf only; a lock-free walk is kept only when the namespace seqlock did not move. if it never settles, ONE walk under `E4NS(w)` (excludes every namespace mutator). Under the object-lock driver **each per-component directory scan also takes that directory's `E4DIR`** (only while it scans; never across the next component) so a mutator's own walk is consistent against a concurrent mutator's dirent write | none when validated (parallel); the `E4NS(w)` settle walk does I/O under the lock, like rename/rmdir |
| `WriteFd` (data) | `E4INODE(ino)` -> `E4GROUP(g)` per run (released before link) -> `E4SW` (counters/WriteSb) ; publish under 5b->6b after release | yes: data blocks, bitmap, descriptor, sb, inode image |
| `Write`/`wr_bounced`/`WriteInodeData` | same as `WriteFd` (recursive under its guard) | yes |
| `TruncateFd` | `E4INODE(ino)` -> free blocks: `E4GROUP(g…)` + `E4SW` | yes |
| `FreeBlock`/`FreeInode` | `E4GROUP(g)` -> `E4SW` | yes |
| `FreeInodeBlocks`/`FreerFlush` | `E4GROUP(g…)` batched -> `E4SW` once | yes |
| `AdjustUsedDirs` | `E4GROUP(g)` | yes |
| `AdjustLinks`/`inode_write_back` | `E4INODE(ino)` (caller usually holds it; guard makes it recursive) | yes |
| `CreateFileAt`/`CreateFile` | `E4NS(r)` -> `E4DIR(parent)` -> new ino: `E4INODE` (image) -> `E4GROUP` (alloc) -> `E4SW` | yes |
| `Mkdir` | `E4NS(r)` -> `E4DIR(parent)` -> `E4INODE(parent, links)` -> `E4GROUP` -> `E4SW` | yes |
| `Unlink` | `E4NS(r)` -> `E4DIR(parent)` -> `E4INODE(ino)` if cached/live -> deferred free (may add `E4GROUP`,`E4SW`) | yes |
| `Rmdir` | `E4NS(w)` -> `E4DIR(parent)` -> `E4INODE(dir)` | yes |
| `Rename` | `E4NS(w)` -> `E4DIR(a)`+`E4DIR(b)` in slot order -> `E4INODE` if replacing (and DIR(moved) for `..`) | yes |
| `Rename` same dir | `E4NS(w)` -> one `E4DIR` | yes |
| `ReapInode` (last ref) | `E4INODE(ino)`? no - ino is dead; `E4GROUP` -> `E4SW` | yes |
| `Mount`/`Unmount` | ALL locks (quiesce): take them in rank order, then release | yes |

Two points need care:

- A publish (`e4_publish`, 5b to 6b) always happens **after** the sleeping lock is
  dropped, never inside it, so no spinlock is taken under a sleeping lock that ranks
  above it.
- The lookup freeze (`StatPathFast`/`ListDirFast`/`OpenFast`) is why a reader does not
  need kls. The namespace syscalls are off kls (`ls_fs.cpp`), so a "busy, take kls and
  redo" fallback would walk the directory blocks with no serializer at all. That is
  exactly the create/rename/unlink race this work was opened to prevent. The seqlock
  still makes the common walk lock-free. The freeze is the rare, correct slow path,
  and it never spins forever: the writer word stops new readers, so it drains and
  gets in.
- **The mutator's own `PathWalk` (the residual race).** The validated seqlock protects
  the *reader* entry points. A namespace mutator (`CreateFile`, `Mkdir`, `Unlink`,
  `WriteFile`'s create) holds `E4MetaWr` for its whole body, so the global seqlock is
  odd for it, and it cannot validate against *other* `E4NS(READ)` mutators' concurrent
  `DirAddEntry`/`DirRemoveEntry`. Its parent walk could therefore scan a directory
  block another mutator is rewriting in place. Those mutators hold that directory's
  `E4DIR`, so `PathWalk` takes the same `E4DIR` around each per-component
  `ReadInode`+`DirLookup` (object-lock mode only; the global-token mode already
  serializes mutators, so its walk stays lock-free to keep the rollback
  byte-identical). It is never held across the next component, so a walk holds at
  most one `E4DIR` and can never join the two-DIR cycle `Rename` orders by slot. See
  §8 for why this race was hard to observe, and for the `kurono.ext4.nobcache` and
  torn-write levers used to probe it.
- `ReapInode` runs after the last fd closes. The inode is already unlinked
  (`i_links_count == 0`), so nobody can open or write it again. It frees blocks (group
  and sb) and the inode bit (group and sb). It takes no inode lock, because it is the
  last user of that inode. The orphan flag under 5b proves that refs hit 0 and no new
  fd can name a dead ino, since the directory entry is already gone and `Open` can no
  longer find it. This is the existing invariant, unchanged.

---

## 8. Implementation steps (each correct alone, each tested alone)

The transition keeps the global token as a **safety net** until the last step:
each sleeping lock, when taken, is ALSO registered as "the token is held" so any
code path not yet converted is still serialized. Then the token is removed.

The rollback switch for the whole area is `kurono.ext4.mc=global`. It makes every new
guard take the global token instead of (in addition to) its object lock, so the
driver is byte-for-byte the old single-token driver. The default is the new behaviour
once a step has been checked.

- **a) per-group locks** (`E4GroupLock`) + **`E4Sw`** superblock lock: the alloc/free
  family. Biggest win; frees writers in different groups.
  Test: N threads allocating and freeing in disjoint groups; A/B the block layer
  results; e2fsck clean.
- **b) per-inode locks** (`E4InodeLock`) + **`E4Meta`** sub-sector lock + per-task write
  bounce/error: the data writers. Reads stay lock-free.
  A/B: two, three or four threads appending to different files. The current token's
  contention counter (`TokStats`) drops to the per-object level; add matching counters
  per class.
- **c) directory locks** (`E4DirLock`) + ordered rename across dirs.
- **d) the journal**, only if §9 says the win justifies the amplification and a crash
  test shows a torn update is reachable.
- **e) lift the namespace syscalls off kls** (separate files, `linux_syscall.cpp`): the
  driver side is ready after (c). This is the syscall-side step that turns the design
  into real create/rename parallelism, and it has its own gate. **Already in place**:
  `ls_fs.cpp`'s `kurono.kls.ext4ns` elision (default on) runs `open(O_CREAT)`, `mkdir`,
  `rmdir`, `unlink` and an all-ext4 `rename` without kls. `FsKlsGuard` takes kls only
  when the path is not ext4-owned or the copy/ownership check cannot be done. The
  driver provides their atomicity, and step (c) moved that job from the global token
  to the per-directory and NS locks. So create and rename in different directories are
  now parallel in the kernel too, and nothing further is needed for (e) unless a
  syscall that still takes kls is found. `kurono.kls.ext4ns=global` (or
  `kurono.kls*=global`) restores the kls path for the legacy model.

At the end, remove the global token (`WriterBegin/End` become the per-object
guards) and update `LOCK_ORDER.md`.

Steps a, b and c are implemented, and e is already covered by the existing kls
elision (see above). Step (d), the journal, is partly done. The in-use marker and the
empty-log refusal (§6.1) are in. So is the write-ahead engine (§6.3), which writes the
real jbd2 format, commits and checkpoints it, and is checked against two recoverers.
The live mutators still bypass the engine, though: their metadata writes go straight to
the device. So crash consistency for Kurono's own writes is not wired in yet. Routing
the mutators through it (`Stage` plus a `JbdBegin`/`JbdCommit` bracket per outermost
operation, and a staged block cache) is the remaining mechanical part.

**What step (c) actually had to add beyond §3.3** (both found while implementing it;
the first is a correctness bug in the design as originally written):

- **The directory lock is a separate stripe array from the inode lock.** §3.3 says
  "order two directory locks by inode number", but with a striped lock that is not a
  total order: inos 2 and 65 are slots 2 and 1, inos 1 and 66 are slots 1 and 2, so two
  crossing renames would take the slots in opposite orders and deadlock. The order must
  be by **slot index**. Rename does that (`E4DirPair`), and §5's "E4DIR above E4INODE"
  is made structural by giving DIR its own array. So no dir-to-ino edge can be the
  reverse of another thread's ino-to-dir edge.
- **Path resolution needs a namespace reader/writer lock, not just per-dir locks.**
  Dropping the token means a create's `PathWalk` can resolve a parent directory that a
  concurrent `rmdir` or `rename` is about to remove or move, and then write a dirent
  into an unreachable (soon reaped) directory. The fix is `E4NsLock`: create, mkdir and
  unlink take it **shared** across resolve and mutation (they do not move a directory),
  while rmdir and rename take it **exclusive**. So creates in different directories run
  in parallel, and structural changes serialize against them. Two operating rules
  apply. A task must not take the read side twice on one call chain, because a nested
  read would spin behind a writer that is itself waiting for the outer read, so
  `CreateFileAt` documents that its caller holds it. And nobody takes NS while holding
  DIR.
- Rename is exclusive, so its third `DirSetEntry(src, "..")` on the moved directory
  cannot meet another namespace holder. That is why its lock order need not include the
  moved directory in the pair. If rename is ever made concurrent, that call must become
  part of an ordered three-lock acquisition.

**The mutator-walk race and why it was hard to see.** The per-component `E4DIR` in
`PathWalk` is the fix for a race that is very hard to *see*. A torn dirent read only
bites a lookup for a name that is still valid, such as a mutator's own parent, which no
one is deleting. To hide that name, the tear must land inside the two-byte `rec_len` of
an entry before it in the same block, so the scan jumps over it. That happens with an
unlink coalescing (`prev->rec_len += gone`) or a split of an entry that had slack, which
can be mid-block after an earlier delete. Two bytes, an earlier entry, the target after
it, and the reader's device read inside the writer's gap: that is very narrow. Worse, the
16-slot metadata read cache hands the walker the last consistently-written copy of the
block, so a torn device read is normally never seen at all. To probe it, two test-only
levers were used, both off by default:
`kurono.ext4.nobcache=1` (bypass the block and inode read caches) and `EXT4HOST_TEAR=1`
(the host `img_write` splits a directory-block write into two transfers with a pause
between, so a reader can catch a half-updated block). Under 8 host threads churning one
shared directory (phase `nestrace`, thousands of injected tears, caches off), the
driver without the lock never produced a false ENOENT. That fits the reasoning above and
the 20/20 kernel runs. The lock removes the dependence on that luck, though: a walk that
holds the directory's `E4DIR` cannot overlap the writer at all, torn device writes or
not.

Numbers (host harness, 256 MB 1 KiB-block image, `tools/ext4host`, 20 s runs):
namespace creates/unlinks in separate dirs (`opsscale`) 26.2k files/s at 4
threads on the token vs **41.5k** with the object locks (1.6x), and the token
degrades with thread count (24.0k at 2) while the object locks do not; the
shared-directory + cross-dir-rename stress (`nsstress`) 84.7k vs **106.4k** ns
ops/s at 8 threads (1.26x; rename is serialized by design)
for the table.

---

## 9. Tests that bite (and the numbers)

A change counts only if it passes ALL of these and beats the single-lock
baseline on throughput at 2 and 4 threads (never slower at 1).

1. **Host concurrency harness** (`tools/ext4host`, seconds per run): the same phases
   under N host threads. The host stubs provide two things to make this real: (i)
   per-thread identity for the owner word (the address of a `__thread` byte, unique and
   never mistakable for `cpu+1`), and (ii) genuinely concurrent block I/O to the image
   file (shared `pread/pwrite` on one fd, which the OS makes safe at different offsets).
   A thread bug shows up as an e2fsck failure or a wrong byte, not as a rare kernel
   crash. **This is the main correctness gate**, because it is fast and deterministic:
   - `conc`: N threads each writing and reading back their own files (namespace and
     data), then e2fsck.
   - `scale`: the same work at 1, 2 and 4 threads, with wall time and block call counts.
   - `append`: N threads each appending to their own **existing** file. This is the pure
     data-write path with no namespace kls, which is what step (b) targets.
   - `xaapp`: the kernel ext4test's **`xa record torn` flake** (~1/20), reproduced in
     seconds. `append` alone cannot hit it, because a sequential append keeps each
     file's extents mergeable, so its tree stays depth 0. Here, churner threads allocate
     and free files between appends, so xa.dat's blocks are discontiguous and the extent
     tree grows to depth 1 or 2. A reader does `fstat()` and then `pread()` on the tail,
     exactly like `th_xar` in ext4test.c. Without the fix, the reader sees a **hole inside
     `i_size`** (all zero), because `ExtentSplitLeaf` rewrote the old leaf in place before
     the parent and gen were published (§3.2). With the fix, every record below the size
     reads back whole. Without the fix the phase fails at 1 KiB and 4 KiB in under a
     second, and with it the phase passes in `run.sh`.
   - `ops`, `opsscale` and `nsstress` (step c): a deterministic random op log, dumped and
     diffed between the two lock modes (`diff.sh`), N-thread namespace throughput, and a
     shared-directory create, cross-dir rename, verify and unlink stress with every file's
     bytes checked.
   - `tree` and `mix` (step c): the kernel stress's exact shapes on the host. Whole
     5-directory trees are made and removed under one parent, with a directory moved inside
     the tree, and one shared directory gets fd-chunked creates, two cross-dir renames, a
     byte-verified read and an unlink per iteration. Both run in `run.sh`, so a free/reuse
     or directory-lock regression is caught in seconds rather than only in QEMU.
   - `metarace` and `nestrace` (step c): rename-over a stable name plus create/unlink churn
     in one directory, while the validated lock-free *readers* look it up (`metarace`). The
     same directory is churned while each thread's own *mutator* `PathWalk` resolves a
     subdir through it (`nestrace`). Together they cover both sides of the read/mutate race.
     `run.sh` also runs `nestrace` with `kurono.ext4.nobcache=1` and `EXT4HOST_TEAR=1` when
     `EXT4HOST_STRICT=1` (adversarial torn dirent writes, caches off; §8).
2. **`kurono.ext4test=1` (userprog, `-smp 4`)**: the existing stress already runs pthreads
   against one volume. It must stay `EXT4TEST: PASS`, and the host `e2fsck -fn` on the
   resulting image must be clean. Extend it with a phase that directs writers to
   *different* files and *different* block groups, and asserts every file's content.
3. **Differential test**: the same random operation log (a seed) driven through the
   single-lock driver and the multicore driver must leave an identical file tree (names,
   sizes, bytes) and both `e2fsck` clean. The op log is a text file, so a failure is
   reproducible.
4. **Crash test**: kill the VM (or the host process) mid-run, replay per the normal mount
   path, and `e2fsck -fn` must be clean. Repeat enough to hit each phase. This is
   meaningful because of `crashimg` in `tools/ext4host/run.sh`. It mutates and `_exit`s
   with no unmount, then the harness asserts (i) the image does **not** claim "clean"
   (§6.1 in-use marker), (ii) `e2fsck -fn` is clean after the crash (the write-back order),
   and (iii) the next mount forces read-only and leaves the image byte-identical (`unclean`
   phase). The replay-the-real-journal direction is checked in QEMU (`kurono.ext4replay=1`
   on a seed dirtied by lwext4): "journal replayed" plus a read-write mount. For the
   write-ahead engine itself, the host phase `jbdlog` is the §9.4 gate for the *format*. It
   crashes an image at each commit boundary (no commit record, commit record, full
   checkpoint) and asserts that recovery with both real recoverers, lwext4 `ext4_recover`
   and `e2fsck -E journal_only`, agrees that the commit record is the commit point (§6.3).
   That takes seconds, not a boot.
   The `crashat` phase cuts one create before each of its device writes in turn. That
   write and every later one never happen, and the earlier writes are the exact durable
   prefix a power loss leaves. With `kurono.ext4.journal=1`, every cut point recovers to an
   e2fsck-clean fs after a journal-only `lwext4 ext4_recover`. With the journal off, at
   least one cut leaves a bitmap/gd inconsistency, so the sweep shows that the journal path
   is what closes the window (a 17-write create: 18/18 clean with the journal, 6/9 cut
   points dirty without).
5. **Lock checker on**: a `kurono.lockcheck=1` boot must not print an inversion or a
   "blocking path under a spinlock" line for any ext4 operation.
6. **Numbers**: throughput at 1, 2 and 4 threads for (a) small-file create, (b) append to N
   files, (c) random reads, before and after each step. The table goes in the notes.

---

## 10. What this design does NOT do (on purpose)

- No new spinlock is held across device I/O. Only the sleeping owner-word locks
  are held across I/O.
- No leaf helper takes a lock on its own. The object lock is taken at the
  documented entry (section 7), and the helpers rely on the caller's hold through
  the recurse guard. A leaf that took a lock by surprise would invert the order,
  and lockcheck catches that.
- Percpu superblock deltas wait (section 4.2) until the single sb lock really
  limits throughput.
- The journal waits (section 6) until one operation needs crash consistency.
  Until then, the mount time lwext4 replay is the only jbd2 code.
- The core (section 11) stays in one piece for now. The design keeps the split
  possible, but it waits until the locks are proven in the driver.

---

## 11. The MIT-licensed core

The brief wants the same core liftable into a standalone MIT ext4 library with a
small glue layer and **no Kurono types in the core**. This design already moves
that way:

- **The core owns the on-disk structs and the algorithms** (`Ext4Superblock`,
  `Ext4Inode`, the extent, bitmap, dir and csum code). Those belong to ext4, not
  to Kurono.
- **The glue is the small set of services the driver calls today**: block read and
  write callbacks (already abstract, `Ext4BlockRead/Write`), the heap
  (`KernelHeap::Alloc/Free`), the serial log, the clock, the current task identity
  (for the owner word) and the boot flag reader. Each is a one line adapter in a
  `struct Ext4Env { alloc, free, now, log, self, ... }` that the core takes at
  mount. That struct is the seam.
- **The locks live in the core** (they are fs logic, not OS logic), parameterized
  by `self()` only. The glue supplies `self()`. A host or library build can supply
  a pthread identity, which is what the host harness needs (section 9.1).

So: implement the locks in `ext4.cpp` as designed, then (later) move the file
plus the env struct behind a thin `src/linux/ext4_kurono_glue.cpp`. Do not
sprinkle `KernelHeap`/`SerialLogger` calls into new code; call them through the
existing helpers so the seam stays one place.

---

## 12. Rollback

Each step sits behind a boot flag that restores the single token behaviour for
that class. The one switch that matters is `kurono.ext4.mc=global`. Every guard,
including the namespace RW lock and the directory lock, takes the global token
instead of its own object. It is the rollback for steps a to c, and the tests
compare it with the object locks (`tools/ext4host/diff.sh`). The finer per step
flags (`.grp=global`, `.ino=global`, `.dir=global`) were never added, so
`mc=global` is the only switch kept. After step (e) the global token is gone, and
the flag would be a bug.
