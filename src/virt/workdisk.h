// the workshop's throwaway disk, alive only while a test guest runs. it is a gpt with one fat32
// partition named KURONO, built from a list of files here. reads of a file's sectors go
// to that file, the rest is computed, and writes stay in capped memory blocks.
#pragma once
#include "../kernel/types.h"

namespace WorkDisk {
    // the disk list: one file per line as NAME.EXT SOURCE. SOURCE can be a path, root:NAME.EXT for a
    // KURONO program file, =text for a one-line file, or zero:MB for empty store. a * root: adds
    // every program file not listed. names that might hold somebody's data are refused.
    bool Open(const char* list, uint32_t cow_mb, bool (*may_read)(const char* path), char* why, int cap);
    void Close();
    bool IsOpen();
    uint64_t Sectors();
    bool Read(uint64_t lba, uint32_t n, uint8_t* dst);
    bool Write(uint64_t lba, uint32_t n, const uint8_t* src);
    uint32_t Files();
    uint32_t CowMb();           // memory the writes hold now
    bool     CowFull();         // a write was refused because the cap was reached
}

// end of file.
