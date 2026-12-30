#pragma once
#include <stdint.h>

// MediaFat: rename and remove files below the FAT32 root's MEDIA folder, with long names and
// subdirectories, on a sector backend supplied by the caller. DiskLog passes the KURONO
// partition and the host tests pass a file image.
struct MediaFatGeom {
    uint64_t vol_base;   // byte offset of the volume in the disk
    uint64_t fat_off;    // byte offset of FAT copy 0 in the disk
    uint64_t data_off;   // byte offset of cluster 2 in the disk
    uint64_t fatsz;      // bytes per FAT copy
    uint32_t clus;       // bytes per cluster
    uint32_t root;       // root directory first cluster
    uint32_t totsec;     // total sectors in the volume
    uint32_t nfats;      // number of FAT copies
    uint32_t bps;        // bytes per FAT sector
    uint32_t spc;        // sectors per cluster
    uint32_t rsvd;       // reserved sectors
    uint32_t fsinfo;     // FSInfo sector, 0 = none
    uint32_t bkboot;     // backup boot sector, 0 = none
    uint32_t alloc_hint; // first cluster to look at when FSInfo has no hint
};

struct MediaFatIo {
    void* ctx;
    bool (*read)(void* ctx, uint64_t off, uint32_t len, uint8_t* out);
    // write an arbitrary byte span; scratch is at least scratch_len bytes for read-modify-write
    bool (*write)(void* ctx, uint64_t off, const void* src, uint32_t len,
                  uint8_t* scratch, uint32_t scratch_len);
    bool (*flush)(void* ctx);
    void* (*alloc)(void* ctx, uint32_t bytes);
    void (*free)(void* ctx, void* p, uint32_t bytes);
};

int MediaFatParseGeom(const uint8_t bs[90], uint64_t vol_base, MediaFatGeom* out);
int MediaFatRemove(MediaFatGeom* g, const MediaFatIo* io, const char* rel);
int MediaFatRename(MediaFatGeom* g, const MediaFatIo* io, const char* old_rel, const char* new_rel);
