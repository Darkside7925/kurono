#pragma once
#include <stdint.h>
// the kernel hot swap: what the running kernel, the keeper and the next kernel agree on.
// one block of memory below 4 gb that every kernel is told to leave alone; the two images
// lie elsewhere in the same kind of memory. a change of this layout needs a new version
// number, or an old kernel would read a new block.

#define HOT_MAGIC   0x3150575354484Bull      // "KHTSWP1"
#define HOT_VERSION 1u
#define HOT_EDX     0x544F484Bu              // in edx at the kernel's entry: no beep, no colours on the picture

// offsets in the block
#define HOT_OFF_LOG    0x10000u
#define HOT_LOG_BYTES  0x10000u
#define HOT_OFF_MBI    0x20000u              // one of HOT_MBI_BYTES per image
#define HOT_MBI_BYTES  0x8000u
#define HOT_OFF_CODE   0x30000u
#define HOT_CODE_BYTES 0x10000u
#define HOT_OFF_PML4   0x40000u
#define HOT_OFF_PDPT   0x41000u
#define HOT_OFF_IDT    0x42000u
#define HOT_OFF_STACK  0x50000u              // top, grows down to 0x43000
#define HOT_BYTES      0x50000u

enum HotPhase : uint32_t {
    HOT_IDLE = 0,
    HOT_GO = 1,          // the running kernel handed the machine over
    HOT_TRIAL = 2,       // the new kernel runs and has to prove itself
    HOT_KEPT = 3,        // it did
    HOT_BACK = 4,        // it did not: the old one was started again
};
enum HotCause : uint32_t {
    HOT_C_NONE = 0, HOT_C_PANIC, HOT_C_DEADLINE, HOT_C_ALARM, HOT_C_EARLY_FAULT, HOT_C_ASKED, HOT_C_IMAGE, HOT_C_RESTART,
};

struct HotSeg { uint64_t dst, src, filesz, memsz; };
struct HotImage {
    uint32_t valid, nseg;
    HotSeg   seg[6];
    uint64_t entry, mbi, sum, build;         // entry: 64 bit, as the efi loader enters
    uint64_t room, room_len;                 // the reserved memory it lies in
    char     name[64];
};
struct HotBlock { uint64_t lba, hash; };
#define HOT_BLOCKS 64
enum HotFlag : uint32_t { HOT_F_LOCKED = 1, HOT_F_DARK = 2, HOT_F_ALONE = 4 };   // the screen was locked, off; nobody was asked
#define HOT_BLOCK_BYTES 4096u

struct HotState {
    uint64_t magic;
    uint32_t version, bytes;
    volatile uint32_t phase, cause;
    uint32_t running, next;                  // image numbers
    uint64_t phys;                           // of this block
    HotImage img[2];
    char     reason[256];
    uint64_t tsc_ms;
    uint64_t t_asked, t_go, t_jump, t_kernel, t_desktop, t_kept, t_back;   // tsc
    uint32_t trial_ms, swaps, backs, in_keeper;
    volatile uint64_t deadline;              // tsc, 0 = no trial
    // hardware the keeper has to know
    uint64_t vtd[8]; uint32_t nvtd;
    uint64_t ioapic[8]; uint32_t nioapic;
    uint64_t hpet; int32_t alarm; uint32_t alarm64;   // which timer, -1 = none
    uint32_t bsp_apic, last_bus;             // no card and no bridge's range is past that bus
    uint64_t fb; uint32_t fb_w, fb_h, fb_pitch, fb_bpp;
    uint32_t tco;                            // io base of the armed chipset watchdog, 0 = none
    // what the new kernel is measured against
    uint32_t cpus, keyboards, pointers, ps2;
    uint32_t nblock, lbasz;
    HotBlock block[HOT_BLOCKS];
    uint64_t scratch;                        // lba of a file made for the write test, 0 = none
    uint32_t signed_in, admin_ok, test, flags;
    char     user[32];
    char     what[120];                      // what changed, in the words of who asked
    uint32_t log_len;
    uint64_t fault[6];                       // vector, error, rip, cs, rsp, cr2 of an early fault
};
static_assert(sizeof(HotState) <= HOT_OFF_LOG, "the block's head is too large");

// the checksum of an image: eight bytes at a time
static inline uint64_t hot_sum(const uint64_t* p, uint64_t bytes, uint64_t h = 0xCBF29CE484222325ull) {
    for (uint64_t i = 0; i < bytes / 8; i++) { h ^= p[i]; h *= 0x100000001B3ull; h ^= h >> 29; }
    for (uint64_t i = bytes & ~7ull; i < bytes; i++) { h ^= ((const uint8_t*)p)[i]; h *= 0x100000001B3ull; }
    return h;
}
