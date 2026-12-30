#pragma once
#include <stdint.h>

namespace CowDisk {
    enum { OPEN_OK = 0, OPEN_STALE = 1, OPEN_FULL = 2, OPEN_IO = 3, OPEN_BAD = 4, OPEN_NOPART = 5 };
    const uint32_t FP_LEN = 64;

    // open (or create) the overlay of the base extent [base_lba, base_lba+base_lbas)
    // (device lbas). guid: the partition's unique guid (16 bytes, as stored in the
    // gpt), fp: FP_LEN bytes of fingerprint. a stale or damaged overlay is not
    // touched: OPEN_STALE / OPEN_BAD, msg says why; the caller may Discard and
    // open again. the base range is never written by anything here.
    int  Open(uint64_t base_lba, uint64_t base_lbas, const char* prefix8,
              const uint8_t* guid, const uint8_t* fp, char* msg, int cap);
    bool Active();
    // 512 byte sectors of the virtual disk (the partition's size)
    uint64_t Sectors();
    bool Rw(bool wr, uint64_t sec, uint32_t n, uint8_t* buf);
    bool Flush();                 // header + dirty map pages + nvme flush
    void Close();                 // flush and forget (vm teardown)
    // remove an overlay's files (not while it is open). 0 ok (or nothing there)
    int  Discard(const char* prefix8);
    // keep an old overlay aside under another prefix (map + every chunk); 0 ok (nothing there too)
    int  SetAside(const char* prefix8, const char* aside8);
    // is the overlay of prefix8 stale against this partition's current guid/fingerprint/size?
    // true when a map exists and *stale tells whether Open would say OPEN_STALE
    bool CheckStale(const char* prefix8, const uint8_t* guid, const uint8_t* fp,
                    uint64_t base_lbas, uint32_t lbasz, bool* stale, char* msg, int cap);
    // what is on disk for prefix8 without opening it: slots in use * block size,
    // and whether a map exists at all (settings)
    bool Probe(const char* prefix8, uint64_t* used_bytes, uint32_t* chunks);
    struct Stats {
        uint64_t reads, writes, copyups, base_reads, flushes, errors;
        uint64_t slots_used, block_bytes, chunks;
        bool full;                // a write found the KURONO partition full
    };
    void GetStats(Stats* s);
}

// end of file.
