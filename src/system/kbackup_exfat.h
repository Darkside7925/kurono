// the exFAT backend of the backup target. files are written as contiguous NoFatChain files, the
// bitmap stays current and entry sets carry checksums, so Windows and Linux see ordinary files.
// only the backup folder is touched.
#pragma once
#include "kbackup_vol.h"

namespace BkEx {

// the boot sector says exFAT and the geometry is plausible; writes nothing
bool IsExfat(int dev, uint64_t start_lba, uint64_t sectors, uint32_t* total_sectors_out);

bool Open(BkVol::Vol* v);          // geometry, bitmap and upcase table
void Close(BkVol::Vol* v);
bool FreeSpace(BkVol::Vol* v, uint64_t* free_bytes, uint64_t* longest_run);

// name: a dotted/real name, or an 11-char 8.3 name (interior spaces, no dot)
int  Find(BkVol::Vol* v, uint32_t dir, const char* name, BkVol::Ent* out);
int  List(BkVol::Vol* v, uint32_t dir, BkVol::Ent* out, int max);
int  MkDir(BkVol::Vol* v, uint32_t parent, const char* name, uint32_t* first);
int  Remove(BkVol::Vol* v, uint32_t dir, const char* name);
int  Rename(BkVol::Vol* v, uint32_t dir, const char* from, const char* to);

// sequential writer; `expect` is the file's final size (clusters are reserved
// contiguous up front, NoFatChain), data may be shorter (trailing zeros away)
bool WrOpen(BkVol::Vol* v, BkVol::Wr* w, uint32_t dir, const char* name, uint64_t expect);
bool WrAppend(BkVol::Wr* w, const void* data, uint32_t len);
bool WrClose(BkVol::Wr* w);
void WrAbort(BkVol::Wr* w);

void RdOpen(BkVol::Rd* r, const BkVol::Ent* e);
bool RdAt(BkVol::Vol* v, BkVol::Rd* r, uint64_t off, void* dst, uint32_t len);

}  // namespace BkEx

// end of file.
