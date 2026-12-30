#ifndef LS_MM_H
#define LS_MM_H

#include "ls_internal.h"

class Ext4Vol;

namespace lsx {
// shared pages of ext4 files, ls_e4map.cpp
// for ls_mm.cpp, legal under mm:
int      e4map_file_get(int fd, uint32_t gen);      // the entry of an open slot's file, pinned; -errno
void     e4map_file_pin(int f);
void     e4map_file_put(int f);
uint64_t e4map_page(int f, uint64_t pidx);          // frame with one more reference, 0 = oom
void     e4map_writable(uint64_t phys);             // a writable mapping of the frame exists now
int      e4map_locate(uint64_t phys, uint64_t* pidx);   // entry of a frame, -1 = not ours
void     e4map_unmapping(uint64_t phys);
bool     e4map_any();
// these write to the volume: no mm lock held
void     e4map_drain();
int      e4map_flush(int f);
int      Ext4MapMsync(uintptr_t addr, uint64_t len);    // 0 or the first write error
int      Ext4MapFileSync(int fd, uint32_t gen);
void     Ext4MapReap();                             // the pages of processes that ended
void     Ext4MapFlushAll(Ext4Vol* v);               // null = all; before an unmount
// MAP_SHARED across fork and mremap
bool shared_anon_populate(Process* owner);
int64_t mremap_shared(uintptr_t old_addr, uint64_t old_sz, uint64_t new_sz);
}

#endif  // LS_MM_H
