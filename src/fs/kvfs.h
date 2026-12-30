#pragma once
#include "../kernel/types.h"
#include "../kernel/heap.h"
#include "pathbuf.h"

//  kurono virtual file system - full hierarchical fs with posix semantics

#define KVFS_MAX_NAME     256  // 255 bytes and the nul, like linux
#define KVFS_SHORT_NAME   40   // names this short live in the node
#define KVFS_MAX_PATH     4096
#define KVFS_MAX_CHILDREN 512   // Listdir buffer size callers use; a directory itself is not limited by it
#define KVFS_DIR_LIMIT    65536 // entries per directory (children grow on demand)
#define KVFS_MAX_CONTENT  (64 * 1024)  // 64kb - shell cat/grep display chunk (stack-safe)
#define KVFS_MAX_FILE_SIZE (4 * 1024 * 1024)  // 4mb - real per-file storage ceiling
#define KVFS_BLOCK_SIZE   4096

enum KVFSNodeType : uint8_t {
    KVFS_FILE      = 0,
    KVFS_DIR       = 1,
    KVFS_SYMLINK   = 2,
    KVFS_DEVICE    = 3,
    KVFS_PIPE      = 4,
    KVFS_MOUNTPOINT= 5,
};

struct KVFSPermissions {
    uint16_t mode;    // unix-style: rwxrwxrwx (9 bits)
    uint16_t uid;
    uint16_t gid;

    bool can_read(uint16_t u, uint16_t g) const {
        if (u == 0) return true;  // root
        if (u == uid) return (mode & 0400) != 0;
        if (g == gid) return (mode & 040) != 0;
        return (mode & 04) != 0;
    }
    bool can_write(uint16_t u, uint16_t g) const {
        if (u == 0) return true;
        if (u == uid) return (mode & 0200) != 0;
        if (g == gid) return (mode & 020) != 0;
        return (mode & 02) != 0;
    }
    bool can_exec(uint16_t u, uint16_t g) const {
        if (u == 0) return true;
        if (u == uid) return (mode & 0100) != 0;
        if (g == gid) return (mode & 010) != 0;
        return (mode & 01) != 0;
    }
};

struct KVFSNode {
    // points at sname, or at a heap copy of a longer name. change it only with
    // set_name, while the node is out of its parent's hash
    // the pointer stays out of the first bytes, which the heap reuses on free
    char sname[KVFS_SHORT_NAME];
    char* name;
    bool set_name(const char* s);        // kvfs.cpp; false: no memory, unchanged
    void take_name(KVFSNode* from);      // kvfs.cpp: never fails
    KVFSNodeType type;
    KVFSPermissions perms;
    uint32_t size;
    uint32_t created;   // seconds since boot
    uint32_t modified;
    uint32_t accessed;

    KVFSNode* parent;
    // the children array and its name hash grow on demand, so a node stays small. A directory
    // has no fixed entry limit.
    KVFSNode** children;
    int child_count;
    int child_cap;

    // file content (inline for small files)
    uint8_t* content;
    uint32_t content_capacity;

    // symlink target or lazy backing path: inline for short strings, heap for long
    char link_short[256];
    char* link_target;
    bool set_link(const char* s);
    void clear_link();

    // device callbacks
    int (*dev_read)(KVFSNode* node, uint32_t offset, uint32_t len, uint8_t* buf);
    int (*dev_write)(KVFSNode* node, uint32_t offset, uint32_t len, const uint8_t* buf);

    // true: size is valid but the bytes still live in the KFS volume, at
    // link_target (used as the backing path for files, not symlinks). reading
    // materializes or streams them; the node is dropped without any copy at
    // boot, which is the whole point of the lazy /home and /apps restore.
    bool lazy_kfs;

    // open-addressing hash over children[] (index, -1 = empty); hash_size is a
    // power of two >= 2 * child_cap, 0 while the node has no children
    int32_t* hash_table;
    int hash_size;

    // hard links. an extra name is an alias entry that points at the node holding
    // the data (link_to), and the data node chains its aliases through link_next.
    // lookups always hand out the data node.
    KVFSNode* link_to;
    KVFSNode* link_next;

    // what the save has to look at (fs/persist.cpp): the save round this node last changed
    // in, the round something at or below it last changed in, and which inode of the store
    // holds it. a round starts with every save.
    // the state of the bytes: a new number with every change, never used twice. kept: somebody
    // keeps pages of this state (linux/ls_pcache.cpp) and wants to hear when it is over
    uint64_t ver;
    bool     kept;
    uint32_t chg, sub;
    uint32_t save_ino, save_serial;

    // where a listing goes on: each entry of a folder gets the next number when it is added
    // and children[] stays in that order (removing one closes the gap), so "after number n"
    // means the same whatever was deleted or added since. an index did not: rm -r of 300
    // files skipped the ones that moved up.
    uint32_t order, order_top;
    int after(uint32_t n) const {   // index of the first child behind number n
        int lo = 0, hi = child_count;
        while (lo < hi) { const int m = (lo + hi) / 2; if (children[m] && children[m]->order > n) hi = m; else lo = m + 1; }
        return lo;
    }

    bool is_linked() const { return link_to || link_next; }
    bool is_dir() const { return type == KVFS_DIR || type == KVFS_MOUNTPOINT; }
    bool is_file() const { return type == KVFS_FILE; }

    static uint32_t hash_name(const char* s) {
        uint32_t h = 2166136261u;
        while (*s) { h ^= (uint8_t)*s++; h *= 16777619u; }
        return h;
    }

    KVFSNode* find_child(const char* n) const {
        KVFSNode* e = find_entry(n);
        return (e && e->link_to) ? e->link_to : e;
    }

    // the directory entry itself, which may be an alias
    KVFSNode* find_entry(const char* n) const {
        if (child_count == 0 || hash_size == 0) return nullptr;
        uint32_t h = hash_name(n) & (uint32_t)(hash_size - 1);
        for (int probe = 0; probe < hash_size; probe++) {
            int slot = (int)((h + (uint32_t)probe) & (uint32_t)(hash_size - 1));
            int32_t idx = hash_table[slot];
            if (idx < 0) return nullptr;
            if (idx < child_count && children[idx] && str_eq(children[idx]->name, n))
                return children[idx];
        }
        return nullptr;
    }

    void rebuild_hash();                 // kvfs.cpp
    bool add_child(KVFSNode* c);         // kvfs.cpp: grows children/hash
    void changed();                      // kvfs.cpp: the next save looks at this node
    void free_child_arrays();            // kvfs.cpp

    bool remove_child(const char* n) {
        for (int i = 0; i < child_count; i++) {
            if (children[i] && str_eq(children[i]->name, n)) {
                for (int j = i; j < child_count - 1; j++)
                    children[j] = children[j + 1];
                child_count--;
                rebuild_hash();
                changed();
                return true;
            }
        }
        return false;
    }

private:
    static bool str_eq(const char* a, const char* b) {
        while (*a && *b) { if (*a != *b) return false; a++; b++; }
        return *a == 0 && *b == 0;
    }
};

class Ext4Vol;   // null = legacy static volume

struct KVFSFileDesc {
    KVFSNode* node;
    uint32_t offset;
    uint8_t flags;  // 1=read, 2=write, 4=append
    bool open;
    // open-file-description owners: 1 at Open, +1 per dup/fork alias. the last
    // Release closes the slot, so the alias count is the single ownership test
    // (replaces g_kvfs_extra's load-then-Close race).
    uint16_t refs;
    // mount-backed fd: node is null, the data lives on an ext4 volume;
    // e4fd/e4gen are the Ext4 open slot, mount_* keep the mount entry pinned
    // until the last alias closes.
    bool     mount;
    int      e4fd;
    uint32_t e4gen;
    uint32_t mount_dev;
    uint32_t mount_ino;
    uint32_t mount_eid;      // exact mount entry (pin identity)
    uint8_t  mount_flags;
    Ext4Vol* mount_vp;
    char*    mpath;   // volume-relative path, heap-owned while mount is set
};

#define KVFS_MAX_FDS 4096   // global open-file table (was 64: tool-running sessions leaked it dry)

enum KVFSError {
    KVFS_OK = 0,
    KVFS_ERR_NOT_FOUND = -1,
    KVFS_ERR_EXISTS = -2,
    KVFS_ERR_NOT_DIR = -3,
    KVFS_ERR_IS_DIR = -4,
    KVFS_ERR_FULL = -5,
    KVFS_ERR_PERM = -6,
    KVFS_ERR_NO_MEM = -7,
    KVFS_ERR_NOT_EMPTY = -8,
    KVFS_ERR_INVALID = -9,
    KVFS_ERR_NO_FD = -10,
    KVFS_ERR_BUSY = -11,   // a media file is open or playing
    KVFS_ERR_FAULT = -14,   // a program's buffer that is not its own
};

// metadata copied out under g_vfs_lock, so a caller can drop the lock before it
// touches user memory (stat/fstat without kls).
struct KVFSStatInfo {
    uint64_t ino;
    uint32_t mode;      // permission bits only (the caller adds the S_IFMT type)
    uint32_t type;      // KVFSNodeType
    uint32_t nlink;
    uint32_t uid, gid;
    uint64_t size;
    uint64_t blksize;
    uint64_t blocks;
    uint64_t atime, mtime, ctime;
    uint64_t dev;       // st_dev: 1 for KVFS, the mount's id for a volume
    char     link_target[256];
    char*    link_long;
    KVFSStatInfo() : ino(0), mode(0), type(0), nlink(0), uid(0), gid(0), size(0),
                     blksize(0), blocks(0), atime(0), mtime(0), ctime(0), dev(0),
                     link_long(nullptr) { link_target[0] = 0; }
    ~KVFSStatInfo() { if (link_long) KernelHeap::Free(link_long); }
    KVFSStatInfo(const KVFSStatInfo&) = delete;
    KVFSStatInfo& operator=(const KVFSStatInfo&) = delete;
    const char* LinkTarget() const { return link_long ? link_long : link_target; }
    void SetLink(const char* s);
    void ClearLink() { if (link_long) { KernelHeap::Free(link_long); link_long = nullptr; } link_target[0] = 0; }
};

// one directory entry copied out under g_vfs_lock (getdents without kls).
struct KVFSEntry {
    uint64_t ino;
    uint32_t type;      // KVFSNodeType
    uint32_t place;     // start for the listing that goes on behind this entry (ListNode only)
    char     name[256];  // a volume's names are longer than KVFS_MAX_NAME
};

// one entry of a directory as the save sees it, copied out under g_vfs_lock
struct KVFSSaveEnt {
    const void* id;       // which node, never followed
    uint32_t type;        // KVFSNodeType, of the file behind a hard link
    uint32_t mode, uid, gid, mtime;
    uint32_t size;
    uint32_t chg, sub;
    uint32_t save_ino, save_serial;
    bool     on_store;    // the bytes are still the ones on the store, in save_ino
    bool     media;       // one of the files in the MEDIA folder of the partition: kept there, never in the store
    char     name[256];
};

//  kvfs - main filesystem class

class KVFS {
public:
    static void Init();

    // the entries of a directory as copies, for a walker that runs while the tree
    // changes. a kernel heap array the caller frees; null when empty or no memory
    // mounted directories too. Listdir, Resolve, Stat, Find, Grep, RmTree and DiskUsage
    // hand out or walk ram nodes: they refuse a mounted path and say so
    static KVFSEntry* ListCopy(const char* path, int* count);

    // path operations
    static KVFSNode* Resolve(const char* path);
    static KVFSNode* ResolveNoFollow(const char* path);   // lstat/readlink
    static KVFSNode* ResolvePath(const char* path, KVFSNode* cwd = nullptr);

    // directory operations
    static int Mkdir(const char* path, uint16_t mode = 0755);
    static int Mkdirs(const char* path, uint16_t mode = 0755);
    static int Rmdir(const char* path);

    // another name for a file
    static int Link(const char* oldpath, const char* newpath, bool follow);
    // true when both paths are names of one node, links not followed
    static bool SameNode(const char* a, const char* b);
    static int MkFifo(const char* path, uint16_t mode);
    static int Listdir(const char* path, KVFSNode** out, int max_count);

    // this creates or replaces a symlink node at the path and builds the compat
    // overlay mapping old top-level names into /kurono.
    static int Symlink(const char* path, const char* target);

    // install the canonical /kurono/* tree + the top-level compat symlinks.
    // MUST run at the earliest fs init (called at the tail of Init() and again
    // after a persistent-tree restore) - before any other code touches a path,
    // so a later Mkdirs("/system/...") resolves THROUGH the symlink instead of
    // materialising a real /system dir.
    static void InstallCanonicalLayout();

    // file operations
    static int CreateFile(const char* path, uint16_t mode = 0644);
    static int CreateFileExclusive(const char* path, uint16_t mode = 0644);   // EXISTS when the name is taken
    static int WriteFile(const char* path, const void* data, uint32_t len);
    // point a file at read-only data that outlives it (an embedded kernel blob)
    // instead of copying it onto the heap. content_capacity 0 marks it borrowed:
    // every write path already reallocates when capacity is short, so the first
    // write copies it out, and Free() ignores the non-heap pointer.
    static int WriteFileStatic(const char* path, const void* data, uint32_t len);
    static int AppendFile(const char* path, const void* data, uint32_t len);
    // ranged i/o on a whole-file node (the vm share streams files 4 KB at a
    // time): ReadFileAt returns the bytes copied (0 at/after the end);
    // WriteFileAt overwrites inside the current size only.
    static int ReadFileAt(const char* path, uint32_t offset, void* buf, uint32_t len);
    static int WriteFileAt(const char* path, uint32_t offset, const void* data, uint32_t len);
    // set a file's size (posix truncate / O_TRUNC): shrink cuts the view, grow
    // zero-fills through the normal write path.
    static int Truncate(const char* path, uint32_t size);
    static int ReadFile(const char* path, void* buf, uint32_t max_len);
    // a file whose bytes stay on the KFS volume until read. returns KVFS_OK,
    // ERR_NO_MEM, or ERR_INVALID (path too long for the node's backing slot).
    static int WriteLazyFile(const char* path, uint32_t size);
    // a file whose bytes stay in the KURONO fat32 root file name83 (8.3, space
    // padded) until read: user programs and assets that are not in the kernel image.
    // KVFS_OK, ERR_INVALID, ERR_NO_MEM, ERR_IS_DIR.
    static int WriteRootLazyFile(const char* path, const char* name83, uint32_t size);
    // a file of the KURONO partition's MEDIA folder (DiskLog::MediaScan): read from the disk on
    // demand, never loaded whole, never written back, never saved. IsMedia tells persist.
    static int  WriteMediaFile(const char* path, uint32_t first_cluster, uint32_t size);
    static bool IsMedia(const char* path);
    static bool MediaInUse(const char* path);   // open fd or the video player holds it
    // makes a file whose bytes are the slice [tar_off, tar_off+size) of the KURONO FAT32 root
    // file name83 (8.3 name, space padded). This lets a tar be unpacked from the partition
    // without a RAM copy of every member: the archive stays on disk, and each member reads its
    // own range. Returns KVFS_OK, ERR_INVALID or ERR_NO_MEM.
    static int WriteRootTarSliceFile(const char* path, const char* name83, uint32_t tar_off, uint32_t size);
    // lazy-file backing, installed by PersistStore once the KFS volume exists.
    typedef bool    (*LazyEnsureFn)();
    typedef int64_t (*LazyReadFn)(const char* path, uint64_t off, void* buf, uint64_t len);
    static void SetLazyBackend(LazyEnsureFn ensure, LazyReadFn read);
    // bytes [off, off+len) of a node (lazy or resident); <0 on error.
    static int ReadAt(KVFSNode* node, uint32_t off, uint32_t len, void* buf);
    // bytes [off, off+len) straight from the lazy backend by its KFS path, no
    // node pointer: for a reader that dropped the syscall lock and so cannot
    // trust a node it resolved earlier (file-backed mmap prefetch).
    static int ReadLazyPath(const char* kfs_path, uint32_t off, uint32_t len, void* buf);
    // this reads through an open handle under g_vfs_lock and clips to the size. with
    // expect, it errors if the handle now names another file.
    static int ReadHandleAt(int fd, uint32_t off, uint32_t len, void* buf, const void* expect = nullptr);
    // identity (never to be dereferenced by the caller), size and lazy state of an
    // open handle's node, copied under g_vfs_lock; false for a closed/dir handle.
    // ver: the state of the bytes; keep: the caller keeps pages of it (pc_forget tells when it is over)
    static bool HandleInfo(int fd, const void** node_id, uint32_t* size, bool* lazy, uint64_t* ver = nullptr, bool keep = false);
    // this materialises a lazy file with the syscall lock dropped, adopting the
    // buffer only if the node is unchanged. a lazy fd reads from disk.
    static bool FdIsLazy(int fd);
    // the fd's file still has its bytes in the KFS volume at kfs_path, unread and unchanged
    static bool LazyBacking(int fd, const char* kfs_path);
    // the handle names a device node (a dev_read or dev_write callback), or the handle is
    // closed. Such a node keeps kls for its reads and writes, the same rule PRead states
    // (devices keep kls). The callback may take kls, and it runs under g_vfs_lock, which kls
    // may not be waited on from.
    static bool FdIsDevice(int fd);
    static void* AllocLazyContent(uint32_t size, uint32_t* cap_out);
    static bool AdoptLazyContent(KVFSNode* node, const char* kfs_path, uint32_t size, void* buf, uint32_t cap);
    // bring a lazy node fully into ram (used by mutation/copy paths).
    static uint8_t* Materialize(KVFSNode* node);
    static int Unlink(const char* path);

    // file descriptors
    static int Open(const char* path, uint8_t flags);
    static int Read(int fd, void* buf, uint32_t len);
    static int Write(int fd, const void* buf, uint32_t len, bool user = false);   // user: buf is a program's address
    static int Seek(int fd, int32_t offset, int whence);  // 0=set, 1=cur, 2=end
    static int Close(int fd);
    // positional i/o on a kvfs fd: never touches fds[fd].offset, so pread/pwrite
    // need no lseek emulation and no kls. kbuf is KERNEL memory (the caller
    // bounces user buffers); devices return KVFS_ERR_INVALID and keep kls.
    static int PRead(int fd, void* kbuf, uint32_t len, uint32_t off);
    static int PWrite(int fd, const void* kbuf, uint32_t len, uint32_t off);
    // open-file-description owners: dup/fork call Retain, every close Release.
    // Release closes the slot only when the last owner goes.
    static void Retain(int fd);
    static void Release(int fd);

    // copy / move
    static int Copy(const char* src, const char* dst);
    static int Move(const char* src, const char* dst);

    // metadata
    static int Chmod(const char* path, uint16_t mode);
    static int Chown(const char* path, uint16_t uid, uint16_t gid);
    static int ChownLink(const char* path, uint16_t uid, uint16_t gid);   // the link itself
    // mode, owner and mtime of the node at path itself (a link is not followed): the
    // restore of a saved tree.
    static int RestoreMeta(const char* path, uint16_t mode, uint16_t uid, uint16_t gid, uint32_t mtime);
    static int Stat(const char* path, KVFSNode** out);
    // metadata copied out while g_vfs_lock is held: no raw node escapes, so a
    // caller may copy to user memory after the lock is dropped. nofollow is
    // lstat/readlink semantics.
    static int StatInfo(const char* path, KVFSStatInfo* out, bool nofollow = false);
    static int StatInfoByFd(int fd, KVFSStatInfo* out);   // the open node of a kvfs fd
    // directory entries copied out under g_vfs_lock: start 0 = from the beginning, else a
    // place an earlier call gave back. returns the
    // number filled, *next = the place to go on from, and the dir/parent
    // inodes for "." and "..". the caller formats dirents and copies to user
    // after the lock is dropped.
    static int ListNode(const char* path, int start, KVFSEntry* out, int max,
                        int* next, uint64_t* dir_ino, uint64_t* parent_ino);

    // working directory
    static void SetCwd(const char* path);
    static const char* GetCwd();
    static KVFSNode* GetCwdNode();

    // search
    static int Find(const char* path, const char* pattern, KVFSNode** results, int max_results);
    static int Grep(const char* path, const char* pattern, char* output, int max_output);

    // tree builder
    static int RmTree(const char* path);
    static uint32_t DiskUsage(const char* path);
    // this saves changed files: SaveRound numbers a round, ChangedSince checks from
    // it, and SaveEntry and SaveList copy a node or directory.
    static uint32_t SaveRound();
    static bool ChangedSince(const char* path, uint32_t round);
    static bool SaveEntry(const char* path, KVFSSaveEnt* out);
    static KVFSSaveEnt* SaveList(const char* path, int* count);
    static bool SetSaved(const char* path, const void* id, uint32_t ino, uint32_t serial, bool same);
    // the folders the store keeps. a file that is moved out of them leaves the store with the
    // next save, so its bytes come into ram first. StoreMoves counts renames of files and
    // folders inside: a save that saw one has to look again.
    static void SetSaveRoots(const char* const* paths, int n);
    static uint32_t StoreMoves();
    static void MarkChanged(const char* path);
    // a file whose bytes are in inode ino of the store until something writes to it. it can
    // be renamed freely, the number stays.
    static int WriteStoreFile(const char* path, uint32_t size, uint32_t ino, uint32_t serial);
    // files that are open but have no name any more read from the store too: their bytes come
    // into ram before a save gives the blocks away. bytes, for the log.
    static uint64_t KeepNameless();
    static uint32_t CountNodes();   // every node of the tree, counted under the vfs lock

    // helpers
    static KVFSNode* GetRoot();
    static int GetFileSize(const char* path);
    static bool Exists(const char* path);
    static bool IsDir(const char* path);
    static bool IsFile(const char* path);
    // normalise a path (cwd for relative, ~, . / .. / //) - public for the
    // mount forwarding helpers.
    static bool Normalize(const char* input, char* output, int max_len);
    // true when fd is a KVFS fd backed by a mounted volume
    static bool FdIsMount(int fd);
    static uint32_t FdMountDev(int fd);
    static void* FdMountVolume(int fd);
    static int  FdMountFlush(int fd);   // fsync a mount-backed KVFS fd's volume
    // mount-point bit for the datafs mount table: an existing directory node
    // becomes KVFS_MOUNTPOINT (is_dir() stays true) while a mount covers it,
    // and returns to KVFS_DIR on unmount.
    static int  SetMountPoint(const char* path, bool on);
    static bool IsMountPoint(const char* path);
    // a ram path that leads into a mounted directory by another name: the canonical
    // spelling (/kurono/user/home/x for /home/x) or a link in the ram tree. out gets
    // the path under the mount's own name; out may be null
    static bool MountAlias(const char* path, bool follow_final, char* out, int cap);

    // string file helpers
    static int WriteString(const char* path, const char* str);
    static int ReadString(const char* path, char* buf, int max_len);

    // persistence - flatten the whole tree to / rebuild it from a binary blob.
    // Serialize returns bytes written (0 on failure/overflow); Deserialize
    // returns true on success and leaves the live tree untouched on any
    // malformation.
    static size_t Serialize(uint8_t* buffer, size_t maxSize);
    static bool   Deserialize(const uint8_t* buffer, size_t size);

    // panic-path write: a normal WriteFile would deadlock if the handler interrupted
    // its holder. this tries the lock without spinning and skips persistence if busy.
    static bool TryWriteCrashDump(const char* path, const void* data, uint32_t len);

    // the plain bodies of the writers and readers above, without the shared-map and
    // inotify hooks. PReadRaw/PWriteRaw serve the shared file pages; UnlinkRaw the
    // silent replace inside rename.
    static int PReadRaw(int fd, void* kbuf, uint32_t len, uint32_t off);
    static int PWriteRaw(int fd, const void* kbuf, uint32_t len, uint32_t off);
    static int UnlinkRaw(const char* path);
    // `path` with symlinks resolved, and the identity of the node at a path
    static bool CanonPath(const char* path, char* out, int cap, bool follow, bool* is_dir);
    static const void* NodeId(const char* path);
    static const void* FdInfo(int fd, uint32_t* off, char* path, int cap, bool* last_writer);

private:
    static bool NodePath_nolock(const KVFSNode* node, char* out, int cap);
    static int MkdirRaw(const char* path, uint16_t mode);
    static int SymlinkRaw(const char* path, const char* target);
    static int RmdirRaw(const char* path);
    static int CreateFileRaw(const char* path, uint16_t mode);
    static int WriteFileRaw(const char* path, const void* data, uint32_t len);
    static int AppendFileRaw(const char* path, const void* data, uint32_t len);
    static int WriteFileAtRaw(const char* path, uint32_t offset, const void* data, uint32_t len);
    static int ReadFileRaw(const char* path, void* buf, uint32_t max_len);
    static int ReadRaw(int fd, void* buf, uint32_t len);
    static int WriteRaw(int fd, const void* buf, uint32_t len, bool user);
    static int TruncateRaw(const char* path, uint32_t size);
    static int CloseRaw(int fd);
    static int CopyRaw(const char* src, const char* dst);
    static int StreamFile(const char* src, const char* dst, bool keep_all);
    static int MoveRaw(const char* src, const char* dst);

    static KVFSNode* root;
    static KVFSNode* cwd;
    static char cwd_path[KVFS_MAX_PATH];
    static KVFSFileDesc fds[KVFS_MAX_FDS];

    // unlocked cores
    // These contain the real logic and assume g_vfs_lock is ALREADY held.
    // The public methods above are thin wrappers that take g_vfs_lock once
    // and delegate here, so a public op that needs another op calls the
    // _nolock core instead of re-entering the (non-recursive) lock.
    static KVFSNode* Resolve_nolock(const char* path);
    static KVFSNode* ResolveNoFollow_nolock(const char* path);
    static KVFSNode* ResolvePath_nolock(const char* path, KVFSNode* from = nullptr, int depth = 0);
    // the read/write cores: caller holds g_vfs_lock, kbuf is KERNEL memory only
    // (Read/Write bounce user buffers through a kernel buffer first).
    static int Read_nolock(int fd, void* kbuf, uint32_t len);
    static int Write_nolock(int fd, const void* kbuf, uint32_t len);
    static int Mkdirs_nolock(const char* path, uint16_t mode = 0755);
    static int Symlink_nolock(const char* path, const char* target);
    static int CreateFile_nolock(const char* path, uint16_t mode = 0644);
    static int CreateFileMode_nolock(const char* path, uint16_t mode, bool exclusive);
    static int CreateFileRawMode(const char* path, uint16_t mode, bool exclusive);
    static int WriteFile_nolock(const char* path, const void* data, uint32_t len);
    static int ReadFile_nolock(const char* path, void* buf, uint32_t max_len);
    static void DetachOpen_nolock(KVFSNode* node);
    static int Unlink_nolock(const char* path);
    static KVFSNode* EntryAt_nolock(const char* path);
    static void DropLinkedEntry_nolock(KVFSNode* e);
    static void UnlinkLinked_nolock(KVFSNode* dir);
    static int Copy_nolock(const char* src, const char* dst);

    static KVFSNode* AllocNode(const char* name, KVFSNodeType type, uint16_t mode = 0755);
    static void FreeNode(KVFSNode* node);
    static void FreeTree(KVFSNode* node);
    static void BuildDefaultTree();
    // serializes one node and its subtree into a buffer, with bounds checks.
    // persist_content decides whether file bytes are written; the tree is always saved.
    static bool SerializeNode(const KVFSNode* node, uint8_t* buffer,
                              size_t maxSize, size_t* pos, uint32_t* count,
                              bool persist_content);
    static bool NormalizePath(const char* input, char* output, int max_len);
    static bool PatternMatch(const char* pattern, const char* str);
    static void FindRecursive(KVFSNode* node, const char* pattern,
                              KVFSNode** results, int max_results, int& count);
};

// kernel mount self-test spawn hook (src/kernel/mount_runner.cpp); checks the
// kurono.mounttest=1 boot flag itself and spawns when set.
void MountTestMaybeSpawn(const char* cmdline);
