// the KFS interface, included once for each instance: KFS (the mounted volume) and
// KFSNext (the snapshot being written). see kfs.h
public:
    //  wire the block device before Format/Mount.
    static void SetBackend(KFSReadFn rd, KFSWriteFn wr, void* ctx);

    //  lay down a fresh empty volume spanning `total_blocks` 4 KB blocks (root
    //  dir created). returns false on a too-small device or i/o error.
    static bool Format(uint32_t total_blocks);

    //  the capacity Format(total_blocks) would create: usable inode slots and data
    //  blocks (after the superblock + bitmap + inode table). lets a caller check
    //  that its data set fits BEFORE formatting over the previous snapshot.
    //  false if the volume would be too small.
    static bool Layout(uint32_t total_blocks, uint32_t* inodes, uint32_t* data_blocks);

    //  mount an existing volume (validates the superblock + crc); loads the
    //  bitmap + inode table into ram for fast operation.
    static bool Mount();
    static bool IsMounted();
    static uint64_t FreeBytes();    // free data blocks x 4 KB, 0 when not mounted
    static uint64_t TotalBytes();   // the volume
    //  free the in-ram metadata caches (~36 mb on the 4 gb data disk) and mark
    //  unmounted. writers must Sync() first; a later Mount() re-reads from
    //  disk.
    static void Unmount();
    // bytes the mounted metadata caches hold right now (boot census).
    static uint64_t MetadataBytes();
    //  flush all dirty metadata to disk (call after a batch of writes).
    static bool Sync();

    //  path ops - absolute '/'-separated paths.
    static bool Mkdirs(const char* path);                       // create dir + parents
    static bool WriteFile(const char* path, const void* data, uint64_t len);
    static int64_t ReadFile(const char* path, void* buf, uint64_t max);   // bytes read, -1 on error
    // read [off, off+len) without touching the rest of the file: backs lazy kvfs
    // nodes page by page. returns bytes read (0 at/after EOF), -1 on error.
    static int64_t ReadFileAt(const char* path, uint64_t off, void* buf, uint64_t len);
    static void SetRunReads(bool on);   // kurono.kfsrun=0: ReadFileAt back to one block per command
    static void SetRunVerify(bool on);  // test only: compare every run read against block reads
    static void RunVerifyStats(uint32_t* checked, uint32_t* bad);
    static bool Symlink(const char* path, const char* target);  // create a symlink node
    static int  ReadLink(const char* path, char* buf, int max); // target len, -1 if not a symlink
    static bool Exists(const char* path);
    static bool IsDir(const char* path);
    static bool IsSymlink(const char* path);
    static int64_t FileSize(const char* path);                  // bytes, -1 if absent

    //  enumerate a directory; cb is called per child. returns child count or -1.
    //  (used by the restore walk to rebuild the in-memory KVFS.)
    typedef void (*ListCb)(const char* name, bool is_dir, void* ctx);
    static int  List(const char* path, ListCb cb, void* ctx);

    //  live counters (reset at Format).
    static const KFSStats& Stats();
    static void ResetStats();

    //  layer 6 - incremental snapshot. the 64-bit content fingerprint of the last
    //  saved user-data tree is persisted in the superblock (reserved fields), so a
    //  save can compare the current tree's fingerprint against it and skip the
    //  whole reformat+rewrite when nothing changed. these read/write the MOUNTED
    //  superblock's stored fingerprint; the caller computes the fingerprint.
    static uint64_t MountedFingerprint();              // 0 if not mounted / unset
    static void     SetFingerprint(uint64_t fp);       // stamp it; flushed by Sync()

    //  copy-on-write snapshot (KFSNext only, see kfs_next.cpp). BeginSnapshot starts an
    //  empty tree on the same device whose blocks all come from what `avoid` (the bitmap
    //  of the snapshot in use) leaves free, so nothing the current superblock can reach is
    //  touched. Share points a path at the blocks an unchanged file already has.
    //  CommitSnapshot writes the bitmap and inodes, flushes, and only then the
    //  superblock: one sector, so a power cut leaves the old tree or the new one.
    static bool BeginSnapshot(uint32_t total_blocks, uint32_t inode_count,
                              const uint8_t* avoid, uint32_t avoid_blocks, uint32_t generation);
    static bool Share(const char* path, const KFSInode* src);
    typedef int64_t (*StreamFn)(void* ctx, uint64_t off, void* buf, uint32_t len);
    static bool WriteStream(const char* path, uint64_t len, StreamFn read, void* ctx);
    static bool CommitSnapshot(bool (*flush)());
    static bool OutOfSpace();                          // the last write failed for lack of blocks or inodes

    static const uint8_t* Bitmap(uint32_t* blocks);    // of the mounted volume; null when not mounted
    static uint32_t Generation();
    static uint32_t UsedInodes();
    static bool     GetInode(const char* path, KFSInode* out);
    //  owner, mode and mtime of the last file, directory or link created.
    static void     StampLast(uint16_t mode, uint16_t uid, uint16_t gid, uint32_t mtime);

    //  editing (KFSNext): the new snapshot starts as a copy of the one in use and only what
    //  changed is replaced, so a save costs what changed, not what is stored. a file keeps
    //  its inode number as long as it exists. every block the old superblock can reach stays
    //  as it is until the commit. old: the mounted instance's tables, null for a first
    //  snapshot; total_blocks may be larger than before (the store grew).
    static bool BeginEdit(const KFSSuper* old, const uint8_t* bitmap, const uint8_t* inodes, uint32_t total_blocks);
    static const KFSSuper* Super();                     // null when not mounted
    static const uint8_t* InodeTable();
    static uint32_t NewNode(uint32_t type);             // 0: no memory
    static bool     Node(uint32_t ino, KFSInode* out);  // false for a free or bad number
    static KFSItem* ReadDir(uint32_t ino, int* count);  // heap, the caller frees; null and count -1 on an error
    static bool     WriteDir(uint32_t ino, const KFSItem* items, int n);
    //  the content of a file. pieces that did not change keep their blocks. 1 written,
    //  0 nothing had changed, -1 the source could not be read or an i/o error, -2 no room;
    //  after a negative answer the file is what it was.
    static int      PutFile(uint32_t ino, uint64_t len, StreamFn read, void* ctx);
    static bool     PutLink(uint32_t ino, const char* target);
    static bool     SetMeta(uint32_t ino, uint16_t mode, uint16_t uid, uint16_t gid, uint32_t mtime);   // true: changed
    static void     FreeNode(uint32_t ino);             // this one inode and its blocks
    static uint64_t RoomBytes();                        // what new data may take now, less the part kept for small files
    static int64_t  ReadNodeAt(uint32_t ino, uint32_t serial, uint64_t off, void* buf, uint64_t len);
    static uint32_t Lookup(const char* path);           // inode number, 0 when absent
    //  the committed snapshot becomes the mounted volume without reading it back: KFS takes
    //  KFSNext's tables.
    static bool     Detach(KFSSuper* sb, uint8_t** bitmap, uint32_t* bitmap_bytes, uint8_t** inodes, uint32_t* inodes_bytes);
    static void     Adopt(const KFSSuper& sb, uint8_t* bitmap, uint32_t bitmap_bytes, uint8_t* inodes, uint32_t inodes_bytes);
