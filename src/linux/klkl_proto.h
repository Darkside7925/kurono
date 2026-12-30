#pragma once
//  klkl_proto.h: the wire format between KLS and an LKL file server (klkl,
//  tools/lkl/klkl.c). One server per mounted partition registers itself on
//  /dev/klkl and answers path-based file operations for /mnt/<label>.
//
//  KLS turns a syscall on a path under the mount into one request. The caller
//  parks (restartable, like poll), the server takes the request with
//  KLKL_IOC_GET, does the operation with lkl_sys_* and answers with
//  KLKL_IOC_PUT. Paths are relative to the mount root and always start with
//  '/'. Data travels through a kernel bounce of at most KLKL_MAX_DATA bytes.
//
//  Shared by the kernel (freestanding) and the musl server. Fixed-size
//  integer types only, no pointers in the stored records.
#if defined(__STDC_HOSTED__) && __STDC_HOSTED__
#include <stdint.h>
#else
#include "../kernel/types.h"
#endif

#define KLKL_VERSION   2   // 2: KLKL_WRITE_APPEND in the server
#define KLKL_WRITE_APPEND 1u   // KLKL_OP_WRITE flags bit 0: append at the end inside the server
#define KLKL_MAX_PATH  1024
#define KLKL_MAX_DATA  (128u * 1024u)
#define KLKL_LABEL_MAX 32

// operations (request.op)
enum KlklOp {
    KLKL_OP_GETATTR  = 1,   // path -> KlklStat (lstat: a symlink is reported as one)
    KLKL_OP_READDIR  = 2,   // path, off = cookie -> KlklDirent records; reply.off = next cookie, 0 at the end
    KLKL_OP_READ     = 3,   // path, off, len -> data
    KLKL_OP_WRITE    = 4,   // path, off, data -> result = bytes written; flags bit 0 = append
    KLKL_OP_CREATE   = 5,   // path, mode; flags bit 0 = exclusive, bit 1 = truncate
    KLKL_OP_MKDIR    = 6,   // path, mode
    KLKL_OP_UNLINK   = 7,   // path
    KLKL_OP_RMDIR    = 8,   // path
    KLKL_OP_RENAME   = 9,   // path -> path2
    KLKL_OP_TRUNCATE = 10,  // path, off = new size
    KLKL_OP_STATFS   = 11,  // -> KlklStatfs
    KLKL_OP_FSYNC    = 12,  // path
    KLKL_OP_READLINK = 13,  // path -> target bytes
    KLKL_OP_OPEN     = 14,  // path, flags = linux open flags, mode -> KlklStat of what was opened (O_CREAT/O_TRUNC/O_EXCL done by the server)
};

struct KlklStat {
    uint64_t ino;
    uint64_t size;
    uint64_t blocks;      // 512-byte units
    int64_t  atime_s, mtime_s, ctime_s;
    uint32_t atime_ns, mtime_ns, ctime_ns;
    uint32_t mode;        // S_IF* | permission bits
    uint32_t nlink;
    uint32_t uid, gid;
    uint32_t blksize;
};

struct KlklStatfs {
    uint64_t bsize, blocks, bfree, bavail, files, ffree;
    uint64_t namelen;
    uint64_t fstype_magic;
};

// one directory entry in a READDIR reply; records are 8-aligned
struct KlklDirent {
    uint64_t ino;
    uint16_t reclen;      // whole record, 8-aligned
    uint8_t  type;        // DT_*
    uint8_t  namelen;
    char     name[];      // namelen bytes + NUL
};

// a request as the server sees it (KLKL_IOC_GET copies it out). path and path2
// are NUL terminated; data (WRITE) follows in the caller-supplied buffer.
struct KlklRequest {
    uint32_t id;          // echo in the reply
    uint32_t op;          // KlklOp
    uint64_t off;
    uint64_t len;         // READ: wanted bytes; WRITE: data bytes
    uint32_t mode;
    uint32_t flags;
    uint32_t uid, gid;    // the caller's credentials (informational)
    char     path[KLKL_MAX_PATH];
    char     path2[KLKL_MAX_PATH];
};

struct KlklReply {
    uint32_t id;
    int32_t  result;      // >= 0 ok (bytes for READ/WRITE/READLINK/READDIR), -errno
    uint64_t off;         // READDIR next cookie
    uint64_t dlen;        // data bytes following (READ, READDIR, GETATTR, STATFS, READLINK)
};

// /dev/klkl ioctls (the fd is the server's handle on its mount)
struct KlklRegister {
    char     label[KLKL_LABEL_MAX];   // /mnt/<label>
    uint32_t flags;                   // KLKL_MNT_*
    uint32_t version;                 // KLKL_VERSION
    char     device[64];              // what it serves, for `klkl list` (/dev/nvme0n1p3)
    char     fstype[16];
    int32_t  blkfd;                   // the server's open block fd of the partition (-1: an image file)
    uint32_t pad;
};
#define KLKL_MNT_RW  1u

struct KlklGet {          // in: buf/buflen for the request + WRITE data; out: written
    uint64_t req_ptr;     // KlklRequest*
    uint64_t data_ptr;    // WRITE data lands here
    uint64_t data_cap;
};
struct KlklPut {
    uint64_t reply_ptr;   // KlklReply*
    uint64_t data_ptr;    // reply data
};

#define KLKL_IOC_REGISTER 0x4B4C0001u
#define KLKL_IOC_GET      0x4B4C0002u   // blocks until a request; -EINTR on a signal
#define KLKL_IOC_PUT      0x4B4C0003u
#define KLKL_IOC_PARTS    0x4B4C0004u   // list partitions (KlklPart[], arg = KlklGet with data_ptr/cap)
#define KLKL_IOC_ALLOW    0x4B4C0005u   // KlklName: let LKL write this linux partition (admin prompt), this boot
#define KLKL_IOC_DENY     0x4B4C0006u   // KlklName: take it back; writes stop at once (unmount first, or ext4 is left needing recovery)
#define KLKL_IOC_UMOUNT   0x4B4C0007u   // KlklName = a label: the server gets SIGTERM, flushes and unmounts

struct KlklName { char name[64]; };

// a partition as KLKL_IOC_PARTS reports it: what klkl needs to pick and refuse
struct KlklPart {
    char     name[20];        // nvme0n1p3
    char     label[64];       // gpt partition name
    uint8_t  type_guid[16];
    uint64_t size_bytes;
    uint32_t flags;           // KLKL_PART_*
    uint32_t pad;
};
#define KLKL_PART_KURONO    1u   // the KURONO partition: never served
#define KLKL_PART_PROTECTED 2u   // an installed linux My Linux guards (read-only at most)
#define KLKL_PART_INUSE     4u   // My Linux runs it right now: refused
#define KLKL_PART_ESP       8u
#define KLKL_PART_ALLOWED  16u   // klkl allow: writable by its LKL server while mounted rw
#define KLKL_PART_MOUNTED  32u

// end of file.
