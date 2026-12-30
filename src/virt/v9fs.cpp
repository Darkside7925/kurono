//  kurono os - virtual 9p filesystem implementation
//  maps 9p operations to kvfs (kurono virtual file system)
#include "../fs/pathbuf.h"
#include "v9fs.h"
#include "guest_mem.h"
#include "../fs/kvfs.h"
#include "../fs/vfs_walk.h"   // mount-aware directory walk
#include "../drivers/serial.h"
#include "../kernel/types.h"

// scratch buffer for file i/o (shared across operations, not reentrant)
static uint8_t v9fs_iobuf[V9FS_MAX_IOSIZE + 4096];

bool      V9FS::initialized = false;
V9FS_Fid  V9FS::fids[V9FS_MAX_FIDS];

static int kstrlen(const char* s) {
    int n = 0;
    while (s && s[n]) n++;
    return n;
}

static void kstrcpy(char* dst, const char* src, int max) {
    int i = 0;
    for (; i < max - 1 && src[i]; i++) dst[i] = src[i];
    dst[i] = '\0';
}

static bool kstreq(const char* a, const char* b) {
    while (*a && *b && *a == *b) { a++; b++; }
    return *a == *b;
}

// a name of up to 127 characters from the guest, not a byte from behind its memory
static void guest_name_in(uint64_t gpa, char* out) {
    out[0] = '\0';
    for (int i = 0; i < 127; i++) {
        if (!GuestMemoryManager::ReadGuestPhys(gpa + (uint64_t)i, &out[i], 1)) { out[0] = '\0'; return; }
        if (out[i] == '\0') return;
    }
    out[127] = '\0';
}

// false when it does not fit: a path cut in the middle of a name is another path, "..x" became ".." and
// led out of the shared folder
static bool kpathcat(char* dst, int max, const char* parent, const char* child) {
    int plen = kstrlen(parent);
    int clen = kstrlen(child);
    int i = 0;
    for (; i < max - 1 && i < plen; i++) dst[i] = parent[i];
    // add separator if needed
    if (i > 0 && dst[i - 1] != '/' && i < max - 1) dst[i++] = '/';
    int j = 0;
    for (; j < clen && i < max - 1; j++) dst[i++] = child[j];
    dst[i] = '\0';
    return j == clen && plen < max - 1;
}

//  init - reset all fids

void V9FS::Init() {
    for (int i = 0; i < V9FS_MAX_FIDS; i++) {
        fids[i].active = false;
        fids[i].is_open = false;
        fids[i].is_dir = false;
        fids[i].mode = 0;
        fids[i].offset = 0;
        fids[i].dir_offset = 0;
        fids[i].path[0] = '\0';
    }
    initialized = true;
    SerialLogger::Log("V9FS: Initialized (");
    SerialLogger::LogDec(V9FS_MAX_FIDS);
    SerialLogger::Log(" FID slots)\r\n");
}

//  fid management

int V9FS::AllocFid() {
    for (int i = 1; i < V9FS_MAX_FIDS; i++) { // skip 0 (reserved for root)
        if (!fids[i].active) return i;
    }
    return -1;
}

void V9FS::FreeFid(int fid) {
    if (fid >= 0 && fid < V9FS_MAX_FIDS) {
        fids[fid].active = false;
        fids[fid].is_open = false;
        fids[fid].offset = 0;
        fids[fid].dir_offset = 0;
        fids[fid].path[0] = '\0';
    }
}

bool V9FS::ValidFid(int fid) {
    return fid >= 0 && fid < V9FS_MAX_FIDS && fids[fid].active;
}

//  vmcall dispatch
//
//  register convention (intel standard: regs[0]=rax, [1]=rcx, ...):
//    regs[0] (eax) = 0x20 (hypercall number - already consumed by caller)
//    regs[1] (ecx) = v9fs_op sub-function
//    regs[2] (edx) = arg0 (typically fid)
//    regs[3] (ebx) = arg1
//    regs[6] (esi) = arg2
//    regs[7] (edi) = arg3 (often guest phys addr of buffer)
//
//  on return, regs[0] (eax) = v9fs_err result code.

void V9FS::HandleVMCall(uint64_t* regs) {
    if (!initialized) Init();

    uint32_t op = (uint32_t)regs[1]; // ecx = sub-function
    int result;

    switch (op) {
        case V9FS_VERSION:  result = DoVersion(regs);  break;
        case V9FS_ATTACH:   result = DoAttach(regs);   break;
        case V9FS_WALK:     result = DoWalk(regs);     break;
        case V9FS_OPEN:     result = DoOpen(regs);     break;
        case V9FS_READ:     result = DoRead(regs);     break;
        case V9FS_WRITE:    result = DoWrite(regs);    break;
        case V9FS_CLUNK:    result = DoClunk(regs);    break;
        case V9FS_STAT:     result = DoStat(regs);     break;
        case V9FS_READDIR:  result = DoReadDir(regs);  break;
        case V9FS_CREATE:   result = DoCreate(regs);   break;
        case V9FS_REMOVE:   result = DoRemove(regs);   break;
        default:
            result = V9FS_ENOSYS;
            break;
    }

    regs[0] = (uint64_t)result;
}

//  doversion - negotiate protocol (always succeeds)
//  returns: eax = 0, ecx = max i/o size

int V9FS::DoVersion(uint64_t* regs) {
    regs[1] = V9FS_MAX_IOSIZE; // ecx = max i/o size
    SerialLogger::Log("V9FS: Version negotiated, iosize=");
    SerialLogger::LogDec(V9FS_MAX_IOSIZE);
    SerialLogger::Log("\r\n");
    return V9FS_OK;
}

//  doattach - attach to root ("/"), returns fid 0
//  returns: eax = 0, ecx = root fid (0)

int V9FS::DoAttach(uint64_t* regs) {
    // set up fid 0 as the root directory
    fids[0].active = true;
    fids[0].is_open = false;
    fids[0].is_dir = true;
    fids[0].mode = V9FS_OREAD;
    fids[0].offset = 0;
    fids[0].dir_offset = 0;
    // the guest sees ONE host directory, not all of kvfs: a guest that could
    // walk "/" could rewrite /system/bin. it is also the drop box of the self-
    // hosting loop (source in, kernel out).
    KVFS::Mkdirs(V9FS_ROOT);
    kstrcpy(fids[0].path, V9FS_ROOT, V9FS_MAX_PATH);

    regs[1] = 0; // ecx = root fid
    SerialLogger::Log("V9FS: Attached to root " V9FS_ROOT "\r\n");
    return V9FS_OK;
}

//  dowalk - walk from src_fid along a path element, create new_fid
//  edx(regs[2]) = src_fid
//  ebx(regs[3]) = new_fid (caller chooses)
//  edi(regs[7]) = guest phys addr of null-terminated path element
//  returns: eax = 0 on success

int V9FS::DoWalk(uint64_t* regs) {
    int src_fid = (int)(regs[2] & 0xFFFF);
    int new_fid = (int)(regs[3] & 0xFFFF);

    if (!ValidFid(src_fid)) return V9FS_EBADF;
    if (new_fid < 0 || new_fid >= V9FS_MAX_FIDS) return V9FS_EINVAL;

    // read the path element from guest memory
    char element[128];
    element[0] = '\0';
    uint64_t guest_addr = regs[7];
    guest_name_in(guest_addr, element);

    // one plain name per walk, never above the share root
    for (int i = 0; element[i]; i++) if (element[i] == '/') return V9FS_EINVAL;
    if (kstreq(element, "..") && kstreq(fids[src_fid].path, V9FS_ROOT)) return V9FS_EINVAL;

    // build new path
    char new_path[V9FS_MAX_PATH];
    if (kstreq(element, "..")) {
        // go up one level
        kstrcpy(new_path, fids[src_fid].path, V9FS_MAX_PATH);
        int len = kstrlen(new_path);
        if (len > 1) {
            // find last '/'
            for (int i = len - 1; i > 0; i--) {
                if (new_path[i] == '/') {
                    new_path[i] = '\0';
                    break;
                }
            }
        }
    } else if (element[0] == '\0') {
        // empty walk = clone fid
        kstrcpy(new_path, fids[src_fid].path, V9FS_MAX_PATH);
    } else {
        if (!kpathcat(new_path, V9FS_MAX_PATH, fids[src_fid].path, element)) return V9FS_EINVAL;
    }

    // verify the path exists in kvfs
    bool exists = KVFS::Exists(new_path);
    if (!exists) return V9FS_ENOENT;

    // set up the new fid
    fids[new_fid].active = true;
    fids[new_fid].is_open = false;
    fids[new_fid].is_dir = KVFS::IsDir(new_path);
    fids[new_fid].mode = 0;
    fids[new_fid].offset = 0;
    fids[new_fid].dir_offset = 0;
    kstrcpy(fids[new_fid].path, new_path, V9FS_MAX_PATH);

    return V9FS_OK;
}

//  doopen - open a fid for i/o
//  edx(regs[2]) = fid
//  ebx(regs[3]) = mode (v9fs_oread, etc.)
//  returns: eax = 0 on success, ecx = iounit (max transfer size)

int V9FS::DoOpen(uint64_t* regs) {
    int fid = (int)(regs[2] & 0xFFFF);
    uint32_t mode = (uint32_t)regs[3];

    if (!ValidFid(fid)) return V9FS_EBADF;

    // truncate if requested
    if ((mode & V9FS_OTRUNC) && !fids[fid].is_dir) {
        KVFS::WriteFile(fids[fid].path, nullptr, 0);
    }

    fids[fid].is_open = true;
    fids[fid].mode = mode & 0x03; // keep only read/write bits
    fids[fid].offset = 0;
    fids[fid].dir_offset = 0;

    regs[1] = V9FS_MAX_IOSIZE; // ecx = iounit
    return V9FS_OK;
}

//  doread - read data from an open file fid
//  edx(regs[2]) = fid
//  ebx(regs[3]) = offset
//  esi(regs[6]) = count (max bytes to read)
//  edi(regs[7]) = guest phys addr of destination buffer
//  returns: eax = 0, ecx = bytes actually read

int V9FS::DoRead(uint64_t* regs) {
    int fid = (int)(regs[2] & 0xFFFF);
    uint32_t offset = (uint32_t)regs[3];
    uint32_t count = (uint32_t)regs[6];
    uint64_t guest_buf = regs[7];

    if (!ValidFid(fid) || !fids[fid].is_open) return V9FS_EBADF;
    if (fids[fid].is_dir) return V9FS_EISDIR;
    if (count > V9FS_MAX_IOSIZE) count = V9FS_MAX_IOSIZE;

    // reads just [offset, offset+count) of the file, so any size can cross, not only files
    // that fit an 8 kb scratch buffer.
    int rd = KVFS::ReadFileAt(fids[fid].path, offset, v9fs_iobuf, count);
    if (rd < 0) return V9FS_EIO;
    if (rd == 0) { regs[1] = 0; return V9FS_OK; }
    // write to guest memory through the region-clipped helper. GuestPhysToHost
    // only translates the start address; copying `count` bytes past it would
    // overrun into adjacent host heap when guest_buf sits near a region
    // boundary (a guest vm-escape). WriteGuestPhys re-translates every chunk and
    // fails the moment any byte leaves a single backing region.
    if (!GuestMemoryManager::WriteGuestPhys(guest_buf, v9fs_iobuf, (uint32_t)rd))
        return V9FS_EIO;

    fids[fid].offset = offset + (uint32_t)rd;
    regs[1] = (uint32_t)rd; // ecx = bytes read
    return V9FS_OK;
}

//  dowrite - write data to an open file fid
//  edx(regs[2]) = fid
//  ebx(regs[3]) = offset
//  esi(regs[6]) = count
//  edi(regs[7]) = guest phys addr of source buffer
//  returns: eax = 0, ecx = bytes written

int V9FS::DoWrite(uint64_t* regs) {
    int fid = (int)(regs[2] & 0xFFFF);
    uint32_t offset = (uint32_t)regs[3];
    uint32_t count = (uint32_t)regs[6];
    uint64_t guest_buf = regs[7];

    if (!ValidFid(fid) || !fids[fid].is_open) return V9FS_EBADF;
    if (fids[fid].is_dir) return V9FS_EISDIR;
    if (fids[fid].mode == V9FS_OREAD) return V9FS_EINVAL;
    if (count > V9FS_MAX_IOSIZE) count = V9FS_MAX_IOSIZE;

    // pulled from the guest via the region-clipped helper (see DoRead).
    if (!GuestMemoryManager::ReadGuestPhys(guest_buf, v9fs_iobuf, count))
        return V9FS_EIO;
    // an append at the end or an in-place overwrite, at any size; a hole past the end
    // is refused.
    int existing = KVFS::GetFileSize(fids[fid].path);
    if (existing < 0) existing = 0;
    int r;
    if (offset == (uint32_t)existing) r = KVFS::AppendFile(fids[fid].path, v9fs_iobuf, count);
    else if (offset < (uint32_t)existing) r = KVFS::WriteFileAt(fids[fid].path, offset, v9fs_iobuf, count);
    else return V9FS_EINVAL;
    if (r < 0) return V9FS_EIO;

    fids[fid].offset = offset + count;
    regs[1] = count; // ecx = bytes written
    return V9FS_OK;
}

//  doclunk - release a fid (close)
//  edx(regs[2]) = fid

int V9FS::DoClunk(uint64_t* regs) {
    int fid = (int)(regs[2] & 0xFFFF);
    if (!ValidFid(fid)) return V9FS_EBADF;
    FreeFid(fid);
    return V9FS_OK;
}

//  dostat - get file/directory attributes
//  edx(regs[2]) = fid
//  edi(regs[7]) = guest phys addr of v9fs_stat buffer (output)
//  returns: eax = 0 on success

int V9FS::DoStat(uint64_t* regs) {
    int fid = (int)(regs[2] & 0xFFFF);
    uint64_t guest_buf = regs[7];

    if (!ValidFid(fid)) return V9FS_EBADF;

    V9FS_Stat st;
    st.type = fids[fid].is_dir ? V9FS_TYPE_DIR : V9FS_TYPE_FILE;
    st.mode = fids[fid].is_dir ? 0755 : 0644;
    st.mtime = 0;

    if (fids[fid].is_dir) {
        st.size = 0;
    } else {
        int sz = KVFS::GetFileSize(fids[fid].path);
        st.size = (sz >= 0) ? (uint32_t)sz : 0;
    }

    // extract basename
    const char* p = fids[fid].path;
    const char* last_slash = p;
    for (const char* c = p; *c; c++) {
        if (*c == '/') last_slash = c + 1;
    }
    kstrcpy(st.name, last_slash, sizeof(st.name));

    // write the stat struct to guest memory via the region-clipped helper.
    // GuestPhysToHost only translates the start; writing sizeof(stat) bytes past
    // it would overrun adjacent host heap when guest_buf sits near a region
    // boundary (a guest vm-escape). WriteGuestPhys rejects cross-region.
    if (!GuestMemoryManager::WriteGuestPhys(guest_buf, &st, sizeof(V9FS_Stat)))
        return V9FS_EIO;

    return V9FS_OK;
}

//  doreaddir - read directory entries
//  edx(regs[2]) = fid (must be a directory)
//  ebx(regs[3]) = start index (0-based entry number)
//  esi(regs[6]) = max entries to return
//  edi(regs[7]) = guest phys addr of v9fs_stat[] array
//  returns: eax = 0, ecx = number of entries returned

int V9FS::DoReadDir(uint64_t* regs) {
    int fid = (int)(regs[2] & 0xFFFF);
    uint32_t start = (uint32_t)regs[3];
    uint32_t max_entries = (uint32_t)regs[6];
    uint64_t guest_buf = regs[7];

    if (!ValidFid(fid)) return V9FS_EBADF;
    if (!fids[fid].is_dir) return V9FS_ENOTDIR;

    // clamp max_entries so we don't overflow the guest buffer
    if (max_entries > 16) max_entries = 16;

    // list directory contents through the forwarded ListNode: works for a KVFS
    // dir and for a mounted volume's entries.
    KVFSEntry ents[4];
    int next = 0, total = 0;
    // its start is a count of entries: walk there
    for (uint32_t gone = 0; ; ) {
        const uint32_t left = start - gone;
        total = KVFS::ListNode(fids[fid].path, next, ents, left && left < 4 ? (int)left : 4, &next, nullptr, nullptr);
        if (!left || total <= 0) break;
        gone += (uint32_t)total;
    }
    if (total < 0) total = 0;

    uint32_t returned = 0;
    for (int i = 0; i < total && returned < max_entries; i++) {
        bool isdir = (ents[i].type == KVFS_DIR || ents[i].type == KVFS_MOUNTPOINT);

        V9FS_Stat st;
        st.type = isdir ? V9FS_TYPE_DIR : V9FS_TYPE_FILE;
        st.mode = 0;
        st.mtime = 0;
        st.size = 0;
        PathBuf cp;
        VfsWalk::JoinPath(cp, KVFS_MAX_PATH, fids[fid].path, ents[i].name);
        KVFSStatInfo si;
        if (KVFS::StatInfo(cp, &si, true) == KVFS_OK) {
            st.mode = (uint32_t)si.mode;
            st.size = isdir ? 0 : (uint32_t)si.size;
        }
        kstrcpy(st.name, ents[i].name, sizeof(st.name));

        // write each stat entry through the region-clipped helper. translating only the array
        // base and copying all entries at once would overrun host memory when the array crosses
        // a region; WriteGuestPhys re-translates each chunk and fails at the boundary.
        uint64_t entry_addr = guest_buf + (uint64_t)returned * sizeof(V9FS_Stat);
        if (!GuestMemoryManager::WriteGuestPhys(entry_addr, &st, sizeof(V9FS_Stat))) {
            if (returned == 0) return V9FS_EIO;
            break;
        }
        returned++;
    }

    regs[1] = returned; // ecx = entries returned
    return V9FS_OK;
}

//  docreate - create a file or directory under a fid
//  edx(regs[2]) = parent fid (must be directory)
//  ebx(regs[3]) = new fid to assign to created entry
//  esi(regs[6]) = flags (bit 0 = directory, bit 1 = truncate)
//  edi(regs[7]) = guest phys addr of null-terminated name
//  returns: eax = 0

int V9FS::DoCreate(uint64_t* regs) {
    int parent_fid = (int)(regs[2] & 0xFFFF);
    int new_fid    = (int)(regs[3] & 0xFFFF);
    uint32_t flags = (uint32_t)regs[6];
    uint64_t guest_name = regs[7];

    if (!ValidFid(parent_fid) || !fids[parent_fid].is_dir) return V9FS_ENOTDIR;
    if (new_fid < 0 || new_fid >= V9FS_MAX_FIDS) return V9FS_EINVAL;

    // read name from guest memory
    char name[128];
    name[0] = '\0';
    guest_name_in(guest_name, name);
    if (name[0] == '\0') return V9FS_EINVAL;
    if (kstreq(name, "..") || kstreq(name, ".")) return V9FS_EINVAL;
    for (int i = 0; name[i]; i++) if (name[i] == '/') return V9FS_EINVAL;

    // build full path
    char path[V9FS_MAX_PATH];
    if (!kpathcat(path, V9FS_MAX_PATH, fids[parent_fid].path, name)) return V9FS_EINVAL;

    bool is_dir = (flags & 1);
    if (is_dir) {
        if (KVFS::Mkdir(path) < 0) return V9FS_EIO;
    } else {
        if (KVFS::CreateFile(path) < 0) return V9FS_EIO;
    }

    // assign new fid
    fids[new_fid].active = true;
    fids[new_fid].is_open = true;
    fids[new_fid].is_dir = is_dir;
    fids[new_fid].mode = V9FS_ORDWR;
    fids[new_fid].offset = 0;
    fids[new_fid].dir_offset = 0;
    kstrcpy(fids[new_fid].path, path, V9FS_MAX_PATH);

    return V9FS_OK;
}

//  doremove - delete a file or directory
//  edx(regs[2]) = fid
//  returns: eax = 0 (fid is implicitly clunked)

int V9FS::DoRemove(uint64_t* regs) {
    int fid = (int)(regs[2] & 0xFFFF);
    if (!ValidFid(fid)) return V9FS_EBADF;

    int rc;
    if (fids[fid].is_dir)
        rc = KVFS::Rmdir(fids[fid].path);
    else
        rc = KVFS::Unlink(fids[fid].path);
    FreeFid(fid);
    return (rc >= 0) ? V9FS_OK : V9FS_EIO;
}
