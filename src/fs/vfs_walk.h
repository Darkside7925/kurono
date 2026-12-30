#pragma once

#include "kvfs.h"

namespace VfsWalk {

enum : uint32_t {
    WALK_STAY_MOUNT = 1,   // do not descend into a nested KVFS mount point
};

// depth-first pre-order visit of every entry under `root` (the root itself is
// not visited).  `path` is the full joined path; return false from `cb` to stop
// the walk early.  Returns 0 or a negative KVFS error from ListNode.
typedef bool (*VisitFn)(void* ctx, const char* path, const KVFSEntry& ent, int depth);
int Walk(const char* root, uint32_t flags, VisitFn cb, void* ctx);

// recursive delete; today's KVFS::RmTree when not on a mount.
int RmTree(const char* path);

// recursive byte total of the files below `path`.
uint32_t DiskUsage(const char* path);

// recursive name match: fills `names[0..max-1]` with the basenames that match
// `pattern` (* and ?).  Returns the count.
int Find(const char* path, const char* pattern,
         char names[][KVFS_MAX_NAME], int max);

// line match on one file, formatted "<lineno>: <line>\n" like KVFS::Grep.
// Returns the bytes written to `out` (0 when nothing matched).
int Grep(const char* path, const char* pattern, char* out, int max);

// helpers shared by the walker's callers.
void JoinPath(char* out, int cap, const char* dir, const char* name);
const char* BaseName(const char* path);
bool PatternMatch(const char* pat, const char* s);
bool OnMount(const char* path);   // StatInfo says st_dev != 1

}  // namespace VfsWalk
