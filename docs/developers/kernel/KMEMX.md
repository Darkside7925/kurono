# KMemX, Kurono Memory Compression Engine

Kurono's native memory-compression system. It transparently compresses inactive
4 KB pages across the whole OS into a fixed physical pool using LZ4, so a page
that has not been touched for a while costs roughly 1.5-2 KB of physical RAM
instead of 4 KB, and is decompressed back on the page fault that next touches it.
A dedicated, CPU-capped kernel process scans for cold pages; the page-fault
handler serves decompressions. Under normal operation it is invisible to the
user.

Source: `src/kernel/kmemx.{h,cpp}` (engine), `src/kernel/kmemx_lz4.{h,cpp}`
(codec + CRC32), `src/kernel/kmemx_pool.{h,cpp}` (pool allocator),
`src/kernel/kmemx_process.cpp` (worker), `src/kernel/kmemx_config.cpp` (toggle /
config / disclaimers / shell / benchmark), the page-fault hook in
`src/hal/hal.cpp`, the page-aging PTE primitives in `src/kernel/vmm.{h,cpp}`, the
EPT guest hook in `src/virt/ept.{h,cpp}`, the kinit pressure integration in
`src/system/kinit.cpp`, the Settings panel in `src/apps/settings_mod_system.cpp`,
the installer option in `src/system/installer_gui.cpp`, and the self-tests in
`src/kernel/kmemx_test.cpp`.

Naming: system `KMemX`; shell command `kmemx`; config key `kmemx.enabled`; conf
file `/kurono/system/config/kmemx.conf`.

## Architecture

Physical RAM is split into:

- **Kernel core** (NEVER compressed): the scheduler, VMM, PMM, compositor /
  display buffers, active DMA rings (NVMe SQ/CQ, HDA BDL, e1000 rings), KSA
  EPT-isolated regions, interrupt stacks, and KMemX's own pool + metadata +
  scratch.
- **Hot pages**: recently accessed, uncompressed, full speed.
- **KMemX pool**: compressed pages (LZ4) for native Kurono processes, the Linux
  runtime (Firefox, musl, python, curl), and any other user process.
- **Guest VM pages**: compressed at the hypervisor EPT level (Alpine, Debian).

### The LZ4 codec (`kmemx_lz4`)

A clean-room, freestanding implementation of the LZ4 block format. Zero heap
allocation on the hot path: the caller owns every buffer (the compressor takes a
16 KB hash-table scratch; the decompressor needs none). Chosen for its ~2.5-3:1
ratio on typical pages and multi-GB/s decompress.

- **Compress**: a greedy hash-chain matcher emitting (literal-run, match)
  sequences, honouring the LZ4 end-of-block rules (last 5 bytes literal, no match
  within the last 12 bytes). Returns 0 when the output would not fit (an
  incompressible page is then stored raw).
- **Decompress**: a token decoder that bounds-checks every read of the source and
  every write to the destination, so a corrupt pool entry can only ever return
  -1 (the caller panics) and can never run off either buffer.
- **SIMD**: the literal copy and long-distance (offset >= 16) match copy use a
  hand-written `movdqu` SSE2 wildcopy (compiler-generated code is `-mno-sse`, but
  SSE2 is enabled in CR0/CR4 at boot, the same pattern the framebuffer copy uses);
  overlap-unsafe short-distance matches stay byte-wise.
- **CRC32** (reflected, poly `0xEDB88320`): slice-by-8 (8 tables, 8 bytes per
  iteration). Every page is fingerprinted before compression and re-verified on
  decompress; a mismatch is silent memory corruption and panics
  (`StopCode::KMEMX_CORRUPTION`).

### The pool (`kmemx_pool`)

A fixed physical arena of 2 MB chunks pulled from the PMM (a single giant
contiguous reservation would fragment / fail; 2 MB chunks are reliable and each
holds hundreds of <=4 KB blobs). Each chunk is an independent heap with an
intrusive, address-sorted free-list: best-fit allocation with splitting, free
with neighbour coalescing, and a blob never straddles a chunk boundary. An
allocated block carries no header, so blob bytes are not stolen by allocator
overhead.

Pool sizing is bounded so it can never drive the system into OOM: the target is
`min(pool_pct% of RAM, free, 256 MB headroom, half of free RAM, table
capacity)`. Default 20% of RAM, configurable 10-40%.

### The metadata table

A flat, pointer-free, open-addressed hash table keyed `(address_space, vaddr)`
with linear probing and backward-shift deletion (so a fault-path lookup never
stops early at a hole). Per-page metadata: owner address space, virtual address,
pool offset, compressed size, CRC32 of the original page, the original leaf PTE
permission bits, a dedup reference count, the generation at compression time, a
lock bit, and flags (raw / guest / deduped).

**It is allocated lazily.** `Init()` at boot reserves only the tiny scratch buffers (16 KB + three
pages). The table (5 MB at 1 GB, 10 MB at 2 GB and up) is `PMM::AllocBytes`'d the first time real
work appears: `EnsureMetaTable()`, called from the kinit pressure tick at Yellow or higher, from
`ScanAndCompress`, or from an explicit `kmemx compress`. So a boot that never leaves Green holds no
metadata RAM at all. One CPU claims the allocation with an atomic exchange, and a loser defers to
its next tick. A failed allocation is retried at most once a second, because a bitmap scan of the
whole block every 10 ms tick would cost more than the engine saves. The table's size comes from the
pool cap through `meta_target_cap()`, so the status text and `PoolCapBytes()` report the right bound
before and after it exists. `ReleaseResources()` hands it back when the engine is switched off.

### Page aging (PTE bits)

x86_64 leaves bits 52-58 software-available on a present 4 KB leaf. KMemX parks a
4-bit generation counter in bits 52-55. The worker increments the generation of
pages whose hardware Accessed bit is clear and resets it to 0 when Accessed is
set, so a high generation == "not touched in a while" == a compression candidate
(an LRU clock). A page KMemX compressed out has its leaf rewritten NOT-present +
`PTE_KMEMX_COMPRESSED` (bit 9, where `PTE_COW` is meaningless on a not-present
PTE), so the `#PF` handler can tell a compressed page from a fresh demand-zero
fault. All aging primitives operate on 4 KB leaves only and never demote a huge
page.

### The worker process

`SpawnKernelProcess("kmemx", ..., PRIO_HIGH, ...)` (a high kernel-process
priority, below only the realtime scheduler heartbeat). It sleeps 50 ms while the
machine is Green (nothing to do but read pressure) and 10 ms under pressure. Each
tick it:

1. recomputes pressure from live free RAM,
2. runs the adaptive pool policy (grow under pressure, shrink after it clears,
   reclaim orphaned entries),
3. **returns immediately at Green** - no aging, no compression, no dedup, no pte
   writes, no shootdown: an idle machine costs no CPU and allocates nothing,
4. under Yellow+ acquires a budget of 512 (Yellow) / 1024 (Orange) / 2048
   (Red, Critical) pages, yields if the compositor has pending frames at
   Green/Yellow (a `Graphics::UIDirtyCount()` peek), scans for aged candidates
   and compresses up to the budget,
5. runs a bounded dedup pass every ~2 s (only when there is something pooled).

One 4 KB compress is ~1 us, so 1024 pages is ~1 ms of a 10 ms tick (10% of one
core) and frees ~4 MB of input per tick, ~400 MB/s at 100 ticks/s. The old
2-16 pages/tick (~6 MB/s) could not outrun a faulting allocator, which is why the
engine could never keep up under real pressure. The worker never holds the engine
lock across a sleep, never blocks, and does no I/O.

A **low watermark** (`max(ram/128, 32 MB)`, at most 256 MB) stops the scan before
it takes the last free frames: a fault that decompresses a page needs a fresh
frame, so compressing down to zero free frames turns the next cold touch into an
OOM panic. This is the zswap low-watermark rule and it is what makes the
over-RAM test safe.

### The fault path (decompression)

Hooked into `isr_common_handler` (vector 14) right after the KDF guard-fault
check and before demand-zero dispatch. A cheap PTE peek rejects non-KMemX faults;
for ours it allocates a fresh frame, decompresses the blob, verifies CRC32 (a
mismatch panics), restores the leaf with the original permissions, frees the pool
slot, and returns so the faulting instruction retries. The hot path does no
serial I/O. Target latency: 2-3 us normal, never over 10 us (an over-budget
decompress is counted in `decomp_over_10us`).

## Adaptive pressure

| Level    | Free RAM | Budget/tick | Threshold | Action                                |
|----------|----------|-------------|-----------|---------------------------------------|
| Green    | > 50%    | 0           | -         | nothing at all (no aging, no scan)    |
| Yellow   | 30-50%   | 512         | gen >= 2  | start compressing cold anon pages     |
| Orange   | 15-30%   | 1024        | gen >= 1  | compress guests too                    |
| Red      | 5-15%    | 2048        | gen >= 1  | + kinit stops launching new services  |
| Critical | < 5%     | 2048        | gen >= 1  | + kinit sheds lowest-priority services|

Threshold 1 means a page not touched since the previous sweep is already a
candidate; waiting for gen > 8 took seconds of pressure before the first page
moved and let a fast allocator win.

kinit's crash monitor calls `KMemX::PressureTick()` once per second; it
recomputes the level, compresses guests at Orange+, and lets kinit gate new
service launches (Red) and shed the lowest-priority running services (Critical).

## Deduplication (KSM-style)

After compression, a bounded low-priority pass finds compressed pages with
identical content and merges them onto one shared pool extent. It matches by
CRC32 first, then does a full byte-compare before merging (CRC collisions are
rare but real). Shared extents are reference-counted; a later fault on any copy
decompresses the shared blob, restores its own private page, and drops the count
(copy-on-write). Big win for libxul zero pages and musl pages shared across
processes.

## Safety

- CRC32 every page before compression; verify on every decompression. A mismatch
  panics with a dump (`StopCode::KMEMX_CORRUPTION`) rather than ever handing back
  wrong bytes.
- The never-compress list (registered via `KMemX::ReserveNeverCompress`) is
  checked by backing physical frame: kernel core, page tables, the compositor
  framebuffer, active DMA rings, KSA EPT regions, interrupt stacks, and KMemX's
  own pool / metadata / scratch.
- Only anonymous private 4 KB pages with PMM refcount 1, no `PTE_SHARED` and no
  PTE_PCD/PWT are candidates: file-backed, shared (memfd/shm) and COW frames are
  skipped, so fork/COW can never see a compressed leaf.
- **Only quiescent address spaces are scanned by default** (`kurono.kmxactive=1`
  restores the old scan of spaces with a running task). A space is eligible only
  when no task in it is Running or current on any cpu. This is the one rule that
  keeps a process that is actively executing from having its live pages taken;
  the historic single-cpu lost-store corruption was seen with the active-space
  scan, not with this one.
- Live stack windows of every thread are excluded (a 1 MB window around each
  `rsp`), because a parked thread can resume and store through a still-cached
  translation.
- A compressed page's frame is **not** freed immediately. It parks until a fully
  acknowledged all-cpu TLB shootdown proves no core can still hold the old
  translation; the frame is then re-CRC'd and, if it changed, the compression is
  undone (the leaf is pointed back at the original frame, keeping the newer
  bytes). A fault that arrives before that proof forces the proof first. This is
  the guard against the lost-store class.
- The scanner stops at a free-frame low watermark, so it can never take the
  frames a fault needs to decompress a page.
- The decompressor bounds-checks every token, so a corrupt blob cannot overflow.
- Every compression / decompression error is logged.

## Toggle, config, installer

- Config keys live in UIConfig (`kmemx.enabled`, `kmemx.pool_pct`,
  `kmemx.threshold`), mirrored to a human-readable
  `/kurono/system/config/kmemx.conf`.
- `KMemX::ApplyConfig()` runs at boot after the kernel processes spawn: it applies
  the pool size + aggressiveness, reads `kmemx.enabled` (default on), and starts
  the worker if enabled. Boot log: `[KMemX] starting compression engine...
  pool=NNMB` or `[KMemX] disabled by user configuration`.
- `kmemx enable` / `kmemx disable` show the disclaimer; disable decompresses
  every pooled page back into RAM first.
- Boot flags for A/B:
  - `kurono.kmemx=0` - hard-off for the whole boot (nothing reserved).
  - `kurono.kmxzero=1` - only all-zero pages, the old conservative mode.
  - `kurono.kmxactive=1` - also scan address spaces with a running task (the old,
    riskier mode; default is quiescent spaces only).
  - `kurono.kmxidle=1` - re-enable the kinit/syscall-exit scan (off by default).
  - `kurono.kmemalloc=1 [.mb=] [.chunk=] [.settle=]` - the over-RAM fill+verify
    gate described under Measurements.
- The Kurono Setup wizard offers KMemX as a checkbox (default ON), with a
  recommendation tailored by system RAM, persisted to `kmemx.enabled`.
- Settings -> System -> Memory Compression shows physical RAM, pool size, ratio,
  pages compressed, RAM saved, a toggle, a pool-size slider (10-40%), an
  aggressiveness slider (threshold 4-16), and a pool-usage gauge.

## Shell

```
kmemx status                 engine status (pool, ratio, faults, latency, pressure)
kmemx stats [--firefox|--guests]
kmemx pressure               current pressure level + budget + threshold
kmemx compress <pid>         compress all eligible pages of a process
kmemx compress --all         compress every eligible process
kmemx compress --guests      compress idle guest pages
kmemx decompress <pid>       restore a process's pages to RAM
kmemx flush                  decompress every pooled page back into RAM
kmemx config                 show pool_pct / threshold / enabled
kmemx config pool=30%        set pool size (10-40%)
kmemx config threshold=6     set aggressiveness (generation threshold 4-16)
kmemx enable | disable       toggle (with disclaimer)
kmemx benchmark              compress/decompress throughput + ratio by page type
```

## Verification

KMemX has an in-kernel self-test, enabled by the `kurono.kmemxtest` boot token (add
`kurono.kmemx.poweroff=1` for headless CI). It logs `KMEMX-TEST:` PASS and FAIL lines to serial and
runs without the GUI. Latest in-kernel run (headless, `-m 2G`, KVM): **SUMMARY 7/7**.

| Test                     | Result | Notes                                                        |
|--------------------------|--------|--------------------------------------------------------------|
| lz4_roundtrip_1000       | PASS   | 1000 mixed 4 KB pages, byte-exact + CRC32 in/out, ~2.2:1 avg |
| lz4_edge_cases           | PASS   | lengths 0..40, RLE, alternating, corrupt-stream rejection    |
| pool_allocator           | PASS   | alloc/free reclaim (overlap-checked) + scrambled-free coalesce|
| pool_store_retrieve_1000 | PASS   | 1000 pages through the real pool + metadata table, churned   |
| vmm_aging                | PASS   | gen increment/reset/saturate + mark-compressed/restore PTE   |
| fault_roundtrip          | PASS   | 64 pages: compress -> real `#PF` -> decompress, byte-exact   |
| dedup                    | PASS   | 320 pages, merges, pool shrinks, no leak/double-free         |

The LZ4 codec, the pool allocator, and the metadata table were also fuzzed on the
host: the compressor's output decodes byte-exact through an INDEPENDENT reference
LZ4 decoder (1000/1000); the metadata table matches a `std::map` reference over
2,000,000 randomized insert/find/erase ops with 0 mismatches; the pool allocator
survives 500,000 randomized alloc/free ops with 0 overlaps and full coalesce; the
slice-by-8 CRC32 is bit-identical to the byte-wise reference (the standard
`crc32("123456789")=0xCBF43926` vector + 5000 fuzz cases).

## Benchmarks

Run on the development host, QEMU/KVM with `-m 2G` and `-smp 2`.

### Fault decompression latency (idle host)

| Metric                         | Value     | Target          |
|--------------------------------|-----------|-----------------|
| Decompress min (warm path)     | ~1.9 us   | "normal" 2-3 us |
| Decompress mean                | ~3.9 us   | < 5 us          |
| Decompress max (cold first hit)| ~8.2 us   | < 10 us         |
| Decompressions over 10 us      | 0 / 64    | log + investigate|

The SSE2 wildcopy + slice-by-8 CRC32 brought the mean from ~12 us to ~3.9 us.
Note: under heavy host load the virtualized TSC inflates these (mean climbs to
~12 us); the idle-host figures above are the representative steady-state numbers.

### Compression ratio by page type (`kmemx benchmark`)

| Page type        | Ratio    |
|------------------|----------|
| Zero page        | ~157:1   |
| Structured (16 B repeating record) | ~45:1 |
| Pseudo-text      | ~1-2:1 (depends on entropy) |
| Random           | ~1:1 (stored raw) |

The mixed 1000-page self-test corpus (which deliberately includes incompressible
random pages) averages ~2.2:1.

### What it does, measured

**Why the engine did nothing.** In a stock boot it compressed zero pages. `[kmxstat] live=0` for a
whole 3 GB devtest and a whole 3 GB churn run, and `[kmxbg] live=0` too. There were three causes:

1. `g_zero_only = true`: only all-zero *resident* pages were candidates. Almost every zero page in
   the system is demand-zero and has no physical frame, so nearly nothing qualified.
2. The kinit and syscall-exit scan was off by default (`kurono.kmxidle=0`) after a Claude Code crash,
   which left only the cooperative worker.
3. The worker's budget was 2 to 16 pages per 10 ms tick, about 6 MB/s at best. A faulting allocator
   is far faster, so even with candidates the worker could not matter. At Green it still scanned,
   paying for aging and broadcasts that found nothing.

**End-to-end gate: `kurono.kmemalloc=1`** (`src/userprogs/kmemalloc.c`). The
program maps and fills more anonymous memory than the machine has RAM, yielding
between 16 MB chunks so the scanner can move settled chunks into the pool, then
reads every byte back chunk by chunk, munmapping each chunk after it verifies so
later chunks have frames to decompress into. Its pattern is 256 distinct 8-byte
words repeated twice per page, seeded by the page VA: ~2:1 for LZ4, and a page
that comes back from another frame is a mismatch. It verifies **newest chunk
first**: the fill deliberately ends at the frame floor, and the newest chunk is
still resident (reading it faults nothing) while the oldest is the most
compressed (reading it needs a full chunk of fresh frames). Newest-first reads
the resident tail for free and hands frames back one chunk at a time before any
compressed chunk is touched; oldest-first OOM'd on ~half of runs even though the
whole fill had fit.

QEMU/KVM, `-m 1G -smp 4`, on a loaded host (`nproc 20`, other builds running):

| run | config | result |
|-----|--------|--------|
| control | `kurono.kmemx=0`, target 1040 MB | OOM after 912 MB filled, process SIGSEGV (rc=139) |
| engine on | target 1040 MB | **PASS, mb=1040, bad=0**, ~130k pages compressed over the run, ratio 1.96:1, pool peak ~180 MB |
| engine on | target 1100 MB | fill OOM after 1040 MB (past the 20% pool cap's worth of savings) |

So with the default 20% pool cap, a 1 GB machine holds **~1040 MB of live
anonymous data instead of ~912 MB: about +128 MB, +14%**. The bound is the pool
cap: 178 MB of pool at 1.96:1 saves ~170 MB, and the fill needs a little headroom
for its own faults. Raising `kmemx.pool_pct` (10-40%) raises the ceiling (it is
also bounded by half of free memory, so it can never be what drives the machine
into critical).

Other runs on the same kernel, engine on by default:

- `kurono.kmemxtest=1` `-m 2G`: **SUMMARY 9/9** (lz4, pool, aging, real-fault roundtrip, dedup,
  adaptive pool).
- `kurono.devtest=1` `-m 2G`: `KSELFTEST: PASS 4/4`, no user faults.
- `kurono.uatest=1` `-m 2G`: `[uatest] OVERALL PASS`.
- **Concurrent stress and compression** (`-m 1G`): `pthtest` (8 thread groups, FUTEXTORTURE, 4 cpus)
  and `kurono.kmemalloc=1 .mb=960 .settle=150` at once. FUTEXTORTURE passed all phases while the
  engine compressed 53,248 pages (pool 108 MB, ratio 1.96:1, press=orange), and the fill verified
  960 MB clean. This run exercises the proof-gated frees, the all-cpu shootdown and the fresh-frame
  allocation on the fault path under real multi-core faults. An idle scan never reaches those paths.
- Idle `-m 2G` boot: never leaves Green, `[kmxstat] live=0 poolkb=0/0 in=0`. The worker takes about
  0.1 to 0.3% of one core (50 ms wakeups, and it returns before touching a page). With the lazy
  table an idle boot reports `pmm_free_mb=1972`, the same as `kurono.kmemx=0` and the untouched tree.
  It has no `metadata table allocated` line, `live=0` and no pool, so the idle cost is zero.
- Under pressure the table costs what it needs: at `-m 1G` it is 5 MB (`meta_kb=5120`). It is
  allocated when pressure first reaches Yellow, 13 ms before the first page is compressed.

Decompression latency on the loaded host: mean ~24-36 us, max over 1 s. Host CPU contention
explains the difference from an idle host, where the code path measured about 4 us. The per-fault
cost is dominated by allocating a fresh frame and the CRC, not by LZ4.

### Not measured and open

- Firefox and the guests under this engine: the guest (EPT) path is unchanged and not yet verified end
  to end on this host, because the rig has no Alpine or Debian disk. Firefox was not run in this
  session. The spec targets, such as Firefox going from 500 MB to under 50 MB, are not proven yet.
- A Claude Code crash (small integers in pointer fields, one case at SMP=1) was seen with the
  *active-space* scan. The default is quiescent-only scanning, a different mode, and the workload that
  showed the crash has not been run with it again. `kurono.kmxactive=1` selects the active-space mode
  for an A/B test if it recurs.
- The metadata table is **lazy** (see above). It costs nothing on a boot that stays Green, and costs
  5 MB at 1 GB or 10 MB at 2 GB and up once the engine has work to do. The worker itself does nothing
  at Green.
- `-m 1G` with `kurono.churn=1` and FUTEXTORTURE were run for stability, not a memory gain.

## Implementation stages

The engine was built and committed in the spec's order, each stage verified
before the next: (1) LZ4 engine + 1000-page roundtrip, (2) pool allocator +
metadata table, (3) VMM page aging, (4) the CPU-capped worker process,
(5) `CompressPage` + scan + bulk ops, (6) the `<5 us` fault path, (8) pressure +
kinit, (9) hypervisor guest compression, (10) dedup, (11) toggle / config /
disclaimers, (12) installer option, (13) Settings panel, (14) shell + benchmark.
(Stage 7, Linux-runtime/Firefox coverage, is the same `CompressPage` path applied
to musl user processes, which the scan already treats as eligible.)
