#pragma once
#include "types.h"

// the fixed physical arena that holds compressed page blobs. it is built from 2mb
// chunks so one huge reservation cannot fail, and each chunk is a self-contained heap
// with best-fit allocation.

namespace KMemXPool {

constexpr uint64_t CHUNK_BYTES = 2ULL * 1024 * 1024;   // 2mb pool chunk
constexpr uint32_t GRAIN       = 16;                    // allocation granularity
constexpr uint32_t MAX_CHUNKS  = 512;                   // up to 1gb pool

// reserve `want_bytes` of pool from the pmm, rounded up to whole 2mb chunks
// (capped at MAX_CHUNKS). returns the bytes actually reserved (0 on failure).
// idempotent-ish: a second call with a larger size adds chunks; smaller is a
// no-op here (SetPoolPct handles safe shrink).
uint64_t Reserve(uint64_t want_bytes);

// total reserved + currently-allocated byte counts. ChunkCount is the number
// of chunks currently reserved (holes left by a release are not counted).
uint64_t TotalBytes();
uint64_t UsedBytes();
uint32_t ChunkCount();

// allocate `n` bytes (1..CHUNK headroom) from the arena. returns a POOL OFFSET
// (a stable handle: chunk_index * CHUNK_BYTES + intra-chunk offset) or
// KMEMX_POOL_NULL on failure. the offset maps to a real pointer via Ptr(). the
// allocator never crosses a chunk boundary.
uint32_t Alloc(uint32_t n);

// free a previous Alloc() result of size `n` (the caller tracks the size in the
// page metadata, so the allocator header stays out of the hot blob bytes).
void Free(uint32_t pool_off, uint32_t n);

// translate a pool offset to a directly-usable kernel pointer (identity-mapped).
// returns nullptr for KMEMX_POOL_NULL.
void* Ptr(uint32_t pool_off);

// grow the arena by reserving more chunks up to `want_bytes` total.
// the pool is adaptive now: it starts empty and the engine grows it in 2mb
// chunks under memory pressure. a chunk slot freed by ReleaseEmpty becomes a
// hole that the next grow refills, so pool offsets of live blobs never move.
// the pmm allocation runs outside the pool lock.
uint64_t GrowTo(uint64_t want_bytes);

// detach up to a number of wholly empty chunks while keeping a minimum reserved, and
// return their bases. the caller frees them after dropping its locks.
int ReleaseEmpty(int max_chunks, uint64_t keep_bytes, uint64_t* bases_out);

// true if `phys` lies inside a currently reserved pool chunk. lockless read of
// the chunk bases; used by the never-compress check.
bool Contains(uint64_t phys);

// largest single allocation the arena can currently satisfy (diagnostic).
uint32_t LargestFree();

// reset the allocator to empty (frees nothing back to the pmm; just marks every
// chunk wholly free). used only by the self-test between cases.
void ResetForTest();

}  // namespace KMemXPool

// the sentinel "no allocation" pool offset. 0 is a valid offset (start of chunk
// 0), so the null handle is all-ones.
constexpr uint32_t KMEMX_POOL_NULL = 0xFFFFFFFFu;

// end of file.
