#pragma once
// mount table in the syscall layer. A 16-entry table of mount points, published with a sequence
// counter so path lookups are lock-free. An entry maps a kurono namespace prefix to an ext4 volume
// subtree. A miss leaves the path to KVFS and the legacy code. Mount and unmount (Add and Remove) take
// one sleeping mount lock, ranked above every ext4 lock. Readers never take it.

#include "../kernel/types.h"
#include "../linux/ext4.h"

class Ext4Vol;   // (src/linux/ext4.h); null = the legacy static volume

enum : uint8_t { KM_RO = 1, KM_NOEXEC = 2, KM_KURONO = 4 /* persist skips it; unmounted last */ };

struct KMountHit {
    Ext4Vol* vol;
    const char* rest;   // volume-relative path, "/" for the volume root
    uint32_t st_dev;
    uint8_t flags;
    uint32_t entry_id;  // exact mount entry (a volume can be mounted at several paths)
};

// Resolved path result for the syscall layer: either a KVFS/legacy path or a
// mounted volume + its volume-relative remainder.  When hit is true the volume
// is pinned and ~KMountPath unpins it.
struct KMountPath {
    bool hit;
    KMountHit m;
    uint32_t entry_id;   // identifies the exact mount entry (same volume can be mounted several times)
    char* full;       // canonical Kurono-namespace path, heap block
    char* rest;       // volume-relative path when hit
    char* buf;
    KMountPath();
    ~KMountPath();
    bool ensure();   // allocate the 2-path scratch on first use
    bool ok() const { return buf != nullptr; }
    KMountPath(const KMountPath&) = delete;
    KMountPath& operator=(const KMountPath&) = delete;
};

namespace MountTable {
    static const int MAX_ENTRIES = 16;

    int  Add(const char* path, Ext4Vol* vol, const char* vol_root, uint8_t flags);
    int  Remove(const char* path);
    bool Lookup(const char* canon_abs_path, KMountHit* hit, char* restbuf, uint32_t restlen);
    void Unpin(const KMountHit& hit);
    int  ForEach(void (*fn)(const char* path, Ext4Vol* v, uint8_t flags, void* arg), void* arg);
    bool IsUnderFlag(const char* canon_abs_path, uint8_t flag);
    bool IsKuronoMountAt(const char* canon_abs_path);   // exact mount point with KM_KURONO

    bool Enabled();              // false with kurono.mounttable=0
    bool Any();                  // enabled and at least one entry
    void RegisterLock();         // lockcheck registration (lazy, idempotent)
    uint32_t Canonicalize(const char* in, char* out, uint32_t outlen);

    // Path-level resolution: canonicalize on the substituted path, find the
    // longest mount prefix at a component boundary, follow symlinks inside a
    // volume (follow_final controls the final component), and re-enter the
    // table from the root for absolute targets (40-hop limit).
    // Returns 0 and fills out (out->hit tells mount vs KVFS), or -errno (ELOOP etc).
    int  Resolve(const char* resolved_kurono, bool follow_final, KMountPath* out);

    // True when mount resolution would change the path's handling (under a mount
    // or non-canonical while the table is non-empty): the elided fast paths take
    // kls and use the slow body.
    bool NeedsSlow(const char* resolved);

    // Map a full Kurono path (as stored in LinuxFd::path) to a volume-relative
    // path.  Returns true on a hit; does not resolve symlinks.
    bool RestOf(const char* full, char* rest, uint32_t restlen, uint32_t* dev_out, uint8_t* flags_out);

    // Volume operation wrappers (legacy static driver until Ext4Vol lands).
    int  VolOpen(const KMountHit& h, const char* path, uint8_t flags);
    int  VolOpenFast(const KMountHit& h, const char* path, uint8_t flags);
    int  VolCreateFile(const KMountHit& h, const char* path, uint16_t mode);
    int  VolCreateFileAt(const KMountHit& h, const char* path, uint16_t mode, uint32_t* ino_out);
    int  VolStat(const KMountHit& h, const char* path, Ext4Inode* out);
    int  VolStatPathFast(const KMountHit& h, const char* path, Ext4Inode* out);
    int  VolStatByFd(const KMountHit& h, int fd, Ext4Inode* out);
    int  VolLookupIno(const KMountHit& h, const char* path, uint32_t* ino);
    bool VolExists(const KMountHit& h, const char* path);
    bool VolIsDir(const KMountHit& h, const char* path);
    bool VolIsFile(const KMountHit& h, const char* path);
    int  VolMkdir(const KMountHit& h, const char* path, uint16_t mode);
    int  VolEnsureParents(const KMountHit& h, const char* path);
    int  VolRmdir(const KMountHit& h, const char* path);
    int  VolUnlink(const KMountHit& h, const char* path);
    int  VolRename(const KMountHit& h, const char* from, const char* to);
    int  VolReadLink(const KMountHit& h, const char* path, char* buf, int max);
    int  VolSymlink(const KMountHit& h, const char* target, const char* path);
    int  VolLink(const KMountHit& h, const char* oldpath, const char* path);   // link(2)
    int  VolSetMeta(const KMountHit& h, const char* path, int32_t mode,
                    int64_t uid, int64_t gid, int64_t atime_s, int64_t mtime_s);
    int  VolTruncatePath(const KMountHit& h, const char* path, uint64_t size);
    int  VolFtruncateFd(const KMountHit& h, int fd, uint64_t size);
    int  VolSync(const KMountHit& h);
    int  VolListDir(const KMountHit& h, const char* path, Ext4DirInfo* entries, int max, uint32_t start);
    int  VolListDirFast(const KMountHit& h, const char* path, Ext4DirInfo* entries, int max, uint32_t start);
    int  VolTruncateFd(const KMountHit& h, int fd);
    uint32_t VolHandleGen(const KMountHit& h, int fd);
    int  VolSeek(const KMountHit& h, int fd, int64_t off, int whence);
    int  VolPReadFd(const KMountHit& h, int fd, uint64_t off, void* buf, uint32_t len, uint32_t gen);
    int  VolWriteFd(const KMountHit& h, int fd, uint32_t gen, bool append, uint64_t pos, const void* buf, uint32_t len);
    int  VolCloseFd(const KMountHit& h, int fd, uint32_t gen);
    uint32_t VolBlockSize(const KMountHit& h);
    bool VolReadOnly(const KMountHit& h);
    int64_t VolFileSize(const KMountHit& h, const char* path);
    int  VolReadWholeFile(const KMountHit& h, const char* path, void* buf, uint32_t max_len);
    int  VolStatFs(const KMountHit& h, uint64_t* blocks, uint64_t* bfree,
                   uint64_t* files, uint64_t* ffree, uint32_t* bsize);
}
