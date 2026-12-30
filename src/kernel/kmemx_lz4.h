#pragma once
#include "types.h"

// a freestanding lz4 block codec with no libc, no stl and no heap. the caller supplies
// every buffer. it was chosen for its ratio on typical pages and fast decompression,
// and the api takes an explicit length.

namespace KMemXLZ4 {

//  the worst-case compressed size for an input of `n` bytes. lz4 can expand
//  incompressible data slightly; a compressor MUST be handed a destination at
//  least this large or it reports failure. matches LZ4_COMPRESSBOUND.
static inline int CompressBound(int n) {
    return n + (n / 255) + 16;
}

//  scratch bytes the compressor needs for its hash table. a 12-bit hash log
//  (4096 entries x 4-byte offsets) is the sweet spot for 4 kb inputs.
constexpr int HASH_LOG     = 12;
constexpr int HASH_SIZE    = 1 << HASH_LOG;          // 4096 entries
constexpr int SCRATCH_BYTES = HASH_SIZE * (int)sizeof(uint32_t);  // 16 kb

//  compress `src_len` bytes from `src` into `dst` (capacity `dst_cap`). `scratch`
//  must be at least SCRATCH_BYTES and is used as the hash table (caller-owned, so
//  the hot path never allocates). returns the compressed byte count, or 0 if the
//  data did not fit in `dst_cap` (the caller then stores the page uncompressed).
//
int Compress(const uint8_t* src, int src_len,
             uint8_t* dst, int dst_cap, void* scratch);

//  decompress exactly `dst_len` bytes (the known original size) from `src`
//  (`src_len` compressed bytes) into `dst`. returns the number of bytes written
//  (== dst_len on success) or -1 on a malformed/overflowing stream. bounds are
//  checked on every token so a corrupt pool entry can never run off the end of
//  either buffer (it returns -1 and the caller panics).
int Decompress(const uint8_t* src, int src_len,
               uint8_t* dst, int dst_len);

// crc32 (ieee 802.3 polynomial, reflected) over `len` bytes. It fingerprints a page before
// compression and checks it after decompression, since a mismatch means silent memory corruption
// and a panic. Slice-by-8, with the table built at init.
uint32_t Crc32(const uint8_t* data, int len);

}  // namespace KMemXLZ4

// end of file.
