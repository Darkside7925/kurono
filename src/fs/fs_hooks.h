// hooks between kvfs, the mm layer and inotify: shared writable file maps and
// file change events. every hook is one counter check while unused.
#ifndef FS_HOOKS_H
#define FS_HOOKS_H

#include "../kernel/types.h"

extern volatile uint32_t g_fmap_live;     // shared file map entries in use
extern volatile uint32_t g_ino_watches;   // inotify watches in use
// kurono.racedelay=1: 2 ms inside a few windows two cpus can meet in, so opentest's cases
// hit them every time. 0 and one compare otherwise.
extern bool g_race_delay;
void race_delay();

namespace lsx {

// shared pages of kvfs files (ls_filemap.cpp). `node` is the identity of a file.
int      fmap_attach(int kfd, bool create);             // entry index, -1 none, -12 full
void     fmap_detach(int idx);
uint64_t fmap_page(int idx, uint64_t pidx);             // frame with one more reference, 0 = oom
int      fmap_locate(uint64_t phys, uint64_t* pidx);    // entry index of a frame, -1 if not ours
void     fmap_flush(const void* node, uint64_t off, uint64_t len);   // len 0 = whole file
void     fmap_flush_all();
void     fmap_sweep();                                  // free pages nobody maps any more
void     fmap_after_write(const void* node, uint64_t off, uint64_t len);
// around a write() to a mapped file and its fmap_after_write, so no writeback of an older
// page lands between the two. -1 = nothing to end, else what fmap_write_end takes.
int      fmap_write_begin(const void* node);
void     fmap_write_end(int idx);
void     fmap_truncated(const void* node, uint64_t size);
void     fmap_renamed(const void* old_node, const char* new_path);

// inotify events by canonical path (ls_inotify.cpp)
void ino_event(const char* path, uint32_t mask, bool is_dir);
void ino_moved(const char* from, const char* to, bool is_dir);
// resolve `path` to the name events carry, then report
void ino_path_event(const char* path, uint32_t mask);

}  // namespace lsx

#endif  // FS_HOOKS_H

// end of file.
