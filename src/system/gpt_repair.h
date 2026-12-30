// gpt partition table repair. inspect both copies and, only when the good copy is at the standard
// place and disk unchanged, rewrite the damaged copy from it. plain callbacks with no heap,
// shared with the host test.
#pragma once
#include <stdint.h>

namespace GptRepair {

enum State : uint32_t {
    HEALTHY = 0,
    PRIMARY_DAMAGED = 1,
    BACKUP_DAMAGED = 2,
    COPIES_DIFFER = 3,   // both valid, different partitions; primary wins
    BOTH_DAMAGED = 4,
    READ_ERROR = 5,
    NOT_GPT = 6,
};

enum { MAX_PARTS = 128 };

struct Dev {
    void*    ctx;
    uint32_t sector_size;   // 512 or 4096
    uint64_t total_lba;
    bool (*read)(void* ctx, uint64_t lba, uint32_t count, void* buf);
    bool (*write)(void* ctx, uint64_t lba, uint32_t count, const void* buf);
    bool (*flush)(void* ctx);
    void (*wait)(void* ctx);             // one lock wait step, sleeps or yields when a task exists
    uint64_t (*now_ms)(void* ctx);       // wall clock, for the 30 s lock timeout
};

struct Part {
    char     name[37];
    uint8_t  type[16];
    uint8_t  unique[16];
    uint32_t index;        // 1-based entry number
    char     type_name[24];
    uint64_t first_lba;
    uint64_t last_lba;
    char     fstype[12];   // best effort from the first sectors
    char     label[40];    // file system label where known
};

struct Fingerprint {
    uint64_t h[2];
};

struct Info {
    uint32_t state;
    bool     repairable;
    bool     primary_valid;
    bool     backup_valid;
    char     reason[192];
    uint64_t backup_lba;      // where the backup copy was found
    uint32_t damaged;         // 0 none, 1 primary, 2 backup
    uint64_t damaged_header_lba;
    uint64_t damaged_entries_lba;
    uint32_t damaged_entries_sectors;
    uint64_t good_header_lba;
    uint64_t good_entries_lba;
    uint32_t good_entries_sectors;
    uint32_t nentries;
    uint32_t esize;
    uint64_t first_usable;
    uint64_t last_usable;
    uint8_t  disk_guid[16];
    uint32_t used_parts;      // all used entries, even past the list
    uint32_t parts_n;
    Part     parts[MAX_PARTS];
    // the backup copy's list when both copies are valid but differ
    uint32_t used_alt;
    uint32_t parts_alt_n;
    Part     parts_alt[MAX_PARTS];
    uint64_t wr_lo[2];        // exact lba ranges repair may write
    uint64_t wr_end[2];
    int      wr_n;
    Fingerprint fp;
};

// fill *out; never writes to dev
void Inspect(const Dev* dev, Info* out);

// re-inspect, check the fingerprint and the standard geometry, then rewrite only
// the damaged copy (entries, flush, header, flush, read back). returns true when
// the disk is healthy afterwards. *out gets the post-repair inspection.
bool Repair(const Dev* dev, const Fingerprint& fp, Info* out, char* why, int cap);

const char* StateName(uint32_t state);
bool CanRepairState(uint32_t state);
uint32_t Crc32(const uint8_t* p, uint32_t n);

}
// end of file.
