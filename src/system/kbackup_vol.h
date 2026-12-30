// a small FAT32 reader and writer over one partition for backup targets. only 8.3 names are used;
// existing long-name entries are skipped. writes are bounds-checked here plus the backup window,
// and the KURONO partition itself goes through DiskLog.
#pragma once
#include "../kernel/types.h"

namespace BkVol {

struct Vol {
    int      dev;              // BlockDev index
    uint32_t ssz;              // device sector size
    uint64_t part_off;         // bytes, from the start of the device
    uint64_t part_len;         // bytes
    uint32_t bps, spc, rsvd, nfats, root, total_clus, clus;
    uint64_t fat_off, fat_len, data_off;   // absolute byte offsets on the device
    uint32_t hint;             // first cluster to try when allocating
    bool     nvme;             // the device is the nvme: share DiskLog's io gate
    bool     writable;
    bool     failed;           // a write or read failed: stop trusting the volume
    // Close() marks FSInfo's free count / next hint unknown (the backup target's
    // convention). true: write the real values instead, for a volume this module
    // finishes writing in one go (the shared ESP the installer fills).
    bool     real_fsinfo;
    // 4 KiB fat window, written back to every fat copy when it moves
    uint8_t* win;
    uint64_t win_rel;
    uint32_t win_span;
    bool     win_dirty;
    uint8_t* dirbuf;           // one cluster
    uint8_t* io;               // IOBYTES scratch
    uint64_t bytes_written;    // a counter for the tests: every write that went out
    char     label[12];
    // exFAT (kbackup_exfat.cpp). clus/root/total_clus above hold the same values.
    bool     exfat;
    uint64_t ex_heap_off;      // absolute byte offset of cluster 2
    uint64_t ex_fat_off;       // absolute byte offset of FAT 0
    uint64_t ex_fat_len;       // bytes per FAT
    uint32_t ex_nfat;
    uint32_t ex_bitmap_len;    // bytes
    uint8_t* ex_bitmap;
    uint32_t ex_bitmap_first;
    uint32_t ex_bitmap_alloc;  // the bitmap file's allocated bytes
    uint8_t  ex_bitmap_flags;
    uint16_t* ex_upcase;       // 65536 upper-case mappings for the name hash
    bool     ex_bitmap_dirty;
    uint32_t ex_hint;
    // the last directory entry sets we saw, so a growing directory can have its
    // stream's allocated size updated (a directory has no 8.3 parent lookup)
    struct ExDir { uint32_t first, set_c, set_o; uint32_t alloc; uint16_t attr; char name[64]; bool valid; };
    ExDir    ex_dir[8];
};

constexpr uint32_t IOBYTES = 1u << 20;

struct Ent {
    char     name[12];         // 11 chars + NUL, 8.3 padded
    char     real[64];         // the VFAT long name / exFAT name in UTF-8
    uint8_t  attr;
    uint8_t  flags;            // exFAT stream flags (bit1 NoFatChain)
    uint32_t first;
    uint32_t size;
    uint32_t ent_c, ent_o;     // where the entry sits (directory cluster, byte offset)
};

// 0 ok. on false, *why is a short reason
bool Open(Vol* v, int dev, uint64_t start_lba, uint64_t sectors, bool writable, const char** why);
void Close(Vol* v);
// make a fresh fat32 volume over [start_lba, +sectors) of a device: only that range is
// written. the caller has already got the user's confirmation.
bool Format(int dev, uint64_t start_lba, uint64_t sectors, const char* label, const char** why);

bool FreeSpace(Vol* v, uint64_t* free_bytes, uint64_t* longest_run);

// directories are addressed by first cluster (v->root for the root)
int  Find(Vol* v, uint32_t dir, const char* n83, Ent* out);   // 0 found, 1 missing, -1 io
// the same with a dotted/real name (what exFAT stores); on a FAT32 volume it
// accepts either form and uses the 8.3 name.
int  FindName(Vol* v, uint32_t dir, const char* name, Ent* out);
int  List(Vol* v, uint32_t dir, Ent* out, int max);           // count, -1 io, -3 too many
int  MkDir(Vol* v, uint32_t parent, const char* n83, uint32_t* first);   // finds or makes
int  Remove(Vol* v, uint32_t dir, const char* n83);           // a file or a whole directory; 0 ok, 1 missing, -1 io
int  Rename(Vol* v, uint32_t dir, const char* from, const char* to);     // 0 ok, 1 missing, 7 exists, -1 io

// sequential file writer: Append as often as you like, Close writes the directory entry
struct Wr {
    Vol*     v;
    uint32_t dir;
    char     name[12];
    char     real[64];         // VFAT long name to write with the entry (empty: 8.3 only)
    uint32_t first, last;      // chain so far
    uint64_t size;             // bytes appended
    uint8_t* buf;              // pending bytes (up to IOBYTES)
    uint32_t pend;
    bool     failed;
    // exFAT: reserved entry slots and the contiguous cluster run for expect bytes
    bool     exfat;
    uint32_t ex_slot_c, ex_slot_o;
    uint32_t ex_alloc;
    uint64_t ex_written;
};
bool WrOpen(Vol* v, Wr* w, uint32_t dir, const char* n83);   // false if the name exists
// same, and the file is stored under its real (long) name as well: VFAT LFN entries
// go in front of the 8.3 entry. false also when the name is longer than LFN allows.
bool WrOpenLong(Vol* v, Wr* w, uint32_t dir, const char* n83, const char* real);
// a writer that knows the final size: exFAT reserves one contiguous run up front
// and can therefore write NoFatChain files; a FAT32 volume ignores expect.
bool WrOpenName(Vol* v, Wr* w, uint32_t dir, const char* name, uint64_t expect);
bool WrAppend(Wr* w, const void* data, uint32_t len);
bool WrClose(Wr* w);       // false on any failure; the entry is written last
void WrAbort(Wr* w);       // give the clusters back, no entry

// sequential file reader
struct Rd { uint32_t first; uint64_t size; uint32_t idx; uint32_t cur; bool exfat; bool contig; };
void RdOpen(Rd* r, const Ent* e);
bool RdAt(Vol* v, Rd* r, uint64_t off, void* dst, uint32_t len);   // len may be up to IOBYTES

bool IsFat32Partition(int dev, uint64_t start_lba, uint32_t* total_sectors_out);
bool IsExfatPartition(int dev, uint64_t start_lba, uint64_t sectors, uint32_t* total_sectors_out);

}  // namespace BkVol

// end of file.
