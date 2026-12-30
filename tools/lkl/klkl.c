#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <signal.h>
#include <time.h>
#include <stdbool.h>
#include <stdarg.h>
#include <lkl.h>
#include <lkl_host.h>
#include "../../src/linux/klkl_proto.h"
#include "../../src/kui/kui_launch_proto.h"

static const char* g_try_fs[] = { "ntfs3", "ext4", "btrfs", "xfs", "exfat", "f2fs", "vfat", "iso9660", "udf", NULL };
static char g_mnt[64];          // LKL mount point of the served fs
static int  g_kfd = -1;         // /dev/klkl
static int  g_rw = 0;
static int  g_verbose = 0;
static volatile sig_atomic_t g_stop = 0;   // SIGTERM (shutdown, klkl umount): flush and unmount
static pthread_rwlock_t g_up = PTHREAD_RWLOCK_INITIALIZER;   // handlers read, the teardown writes
static void on_term(int s) { (void)s; g_stop = 1; }

static void die(const char* m) { fprintf(stderr, "klkl: %s\n", m); exit(1); }

// why a mount failed, one line, for the kernel that started us (--status FILE)
static const char* g_status;
static void why(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void why(const char* fmt, ...) {
    char m[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(m, sizeof(m), fmt, ap);
    va_end(ap);
    fprintf(stderr, "klkl: %s\n", m);
    if (!g_status) return;
    FILE* f = fopen(g_status, "w");
    if (f) { fprintf(f, "%s\n", m); fclose(f); }
}

// the volume's own label (ntfs, ext4, xfs, btrfs), utf-8, "" when it has none
static void fs_label(int fd, char* out, size_t cap) {
    static uint8_t b[4096] __attribute__((aligned(4096)));
    out[0] = 0;
    if (pread(fd, b, sizeof(b), 0) != sizeof(b)) return;
    if (!memcmp(b + 3, "NTFS    ", 8)) {
        uint32_t bps = b[11] | (b[12] << 8), spc = b[13] > 0x80 ? 1u << (256 - b[13]) : b[13];
        uint64_t mft = 0;
        for (int i = 7; i >= 0; i--) mft = (mft << 8) | b[48 + i];
        int c = (int8_t)b[64];
        uint32_t rec = c > 0 ? (uint32_t)c * spc * bps : 1u << -c;
        if (rec != 1024 && rec != 4096) return;
        static uint8_t r[8192] __attribute__((aligned(4096)));
        uint64_t at = mft * spc * bps + 3ull * rec, base = at & ~4095ull;   // record 3 is $Volume
        if (pread(fd, r, sizeof(r), (off_t)base) != sizeof(r)) return;
        uint8_t* m = r + (at - base);
        if (memcmp(m, "FILE", 4)) return;
        uint32_t uo = m[4] | (m[5] << 8), un = m[6] | (m[7] << 8);
        for (uint32_t i = 1; i < un && i * 512 <= rec && uo + i * 2 + 1 < rec; i++) { m[i * 512 - 2] = m[uo + i * 2]; m[i * 512 - 1] = m[uo + i * 2 + 1]; }
        for (uint32_t o = m[20] | (m[21] << 8); o + 24 < rec; ) {
            uint32_t type, len;
            memcpy(&type, m + o, 4); memcpy(&len, m + o + 4, 4);
            if (type == 0xFFFFFFFFu || len < 24 || len > rec - o) return;
            if (type == 0x60 && !m[o + 8]) {
                uint32_t vl, vo = m[o + 20] | (m[o + 21] << 8);
                memcpy(&vl, m + o + 16, 4);
                if (vo + vl > len) return;
                size_t n = 0;
                for (uint32_t i = 0; i + 1 < vl && n + 4 < cap; i += 2) {
                    uint32_t u = m[o + vo + i] | (m[o + vo + i + 1] << 8);
                    if (u < 0x80) out[n++] = (char)u;
                    else if (u < 0x800) { out[n++] = 0xC0 | (u >> 6); out[n++] = 0x80 | (u & 63); }
                    else { out[n++] = 0xE0 | (u >> 12); out[n++] = 0x80 | ((u >> 6) & 63); out[n++] = 0x80 | (u & 63); }
                }
                out[n] = 0;
                return;
            }
            o += len;
        }
        return;
    }
    size_t off = 0, len = 0;
    static uint8_t s[8192] __attribute__((aligned(4096)));
    if (b[1024 + 56] == 0x53 && b[1024 + 57] == 0xEF) { off = 1024 + 120; len = 16; }
    else if (!memcmp(b, "XFSB", 4)) { off = 108; len = 12; }
    else if (pread(fd, s, 4096, 0x10000) == 4096 && !memcmp(s + 0x40, "_BHRfS_M", 8)) {
        snprintf(out, cap, "%.*s", 64, (const char*)s + 0x12b);
        return;
    } else return;
    snprintf(out, cap, "%.*s", (int)len, (const char*)b + off);
}

// path helpers
// request paths are relative to the mount root; reject anything that could
// climb out of it ("..", embedded NULs are impossible after the copy).
static int full_path(const char* rel, char* out, size_t cap) {
    if (!rel || rel[0] != '/') return -LKL_EINVAL;
    for (const char* p = rel; *p; p++)
        if (p[0] == '/' && p[1] == '.' && p[2] == '.' && (p[3] == '/' || p[3] == 0)) return -LKL_EINVAL;
    int n = snprintf(out, cap, "%s%s", g_mnt, rel);
    if (n < 0 || (size_t)n >= cap) return -LKL_ENAMETOOLONG;
    return 0;
}

static void stat_to_wire(const struct lkl_stat* s, struct KlklStat* w) {
    memset(w, 0, sizeof(*w));
    w->ino = s->st_ino; w->size = (uint64_t)s->st_size; w->blocks = (uint64_t)s->st_blocks;
    w->atime_s = s->lkl_st_atime; w->mtime_s = s->lkl_st_mtime; w->ctime_s = s->lkl_st_ctime;
    w->atime_ns = (uint32_t)s->st_atime_nsec; w->mtime_ns = (uint32_t)s->st_mtime_nsec; w->ctime_ns = (uint32_t)s->st_ctime_nsec;
    w->mode = s->st_mode; w->nlink = s->st_nlink; w->uid = s->st_uid; w->gid = s->st_gid; w->blksize = (uint32_t)s->st_blksize;
}

// one request
// fills rep (+ data into out, at most cap bytes). returns the data length.
static uint64_t handle(const struct KlklRequest* rq, const void* wdata, struct KlklReply* rep, void* out, uint64_t cap) {
    char p[KLKL_MAX_PATH + 80], p2[KLKL_MAX_PATH + 80];
    long r;
    uint64_t dlen = 0;
    memset(rep, 0, sizeof(*rep));
    rep->id = rq->id;
    int e = full_path(rq->path, p, sizeof(p));
    if (e) { rep->result = e; return 0; }
    int writes = rq->op == KLKL_OP_WRITE || rq->op == KLKL_OP_CREATE || rq->op == KLKL_OP_MKDIR ||
                 rq->op == KLKL_OP_UNLINK || rq->op == KLKL_OP_RMDIR || rq->op == KLKL_OP_RENAME ||
                 rq->op == KLKL_OP_TRUNCATE;
    if (writes && !g_rw) { rep->result = -LKL_EROFS; return 0; }
    switch (rq->op) {
    case KLKL_OP_GETATTR: {
        struct lkl_stat st;
        r = lkl_sys_newfstatat(LKL_AT_FDCWD, p, &st, LKL_AT_SYMLINK_NOFOLLOW);
        if (r < 0) { rep->result = (int32_t)r; break; }
        if (cap < sizeof(struct KlklStat)) { rep->result = -LKL_EINVAL; break; }
        stat_to_wire(&st, (struct KlklStat*)out);
        dlen = sizeof(struct KlklStat);
        rep->result = 0;
        break;
    }
    case KLKL_OP_READDIR: {
        long fd = lkl_sys_open(p, LKL_O_RDONLY | LKL_O_DIRECTORY, 0);
        if (fd < 0) { rep->result = (int32_t)fd; break; }
        if (rq->off) lkl_sys_lseek(fd, (long)rq->off, LKL_SEEK_SET);
        char buf[8192];
        uint64_t next = 0;
        uint8_t* o = (uint8_t*)out;
        int stop = 0;
        while (!stop) {
            long n = lkl_sys_getdents64(fd, (struct lkl_linux_dirent64*)buf, sizeof(buf));
            if (n < 0) { if (!dlen) rep->result = (int32_t)n; break; }
            if (n == 0) { next = 0; break; }
            for (long i = 0; i < n; ) {
                struct lkl_linux_dirent64* d = (struct lkl_linux_dirent64*)(buf + i);
                size_t nl = strlen(d->d_name);
                if (nl > 255) nl = 255;
                uint16_t rl = (uint16_t)((sizeof(struct KlklDirent) + nl + 1 + 7) & ~7u);
                if (dlen + rl > cap) { stop = 1; break; }   // next = the last full entry's d_off
                struct KlklDirent* w = (struct KlklDirent*)(o + dlen);
                memset(w, 0, rl);
                w->ino = d->d_ino; w->reclen = rl; w->type = d->d_type; w->namelen = (uint8_t)nl;
                memcpy(w->name, d->d_name, nl);
                dlen += rl;
                next = (uint64_t)d->d_off;
                i += d->d_reclen;
            }
        }
        lkl_sys_close(fd);
        if (rep->result >= 0) { rep->result = (int32_t)dlen; rep->off = stop ? next : 0; }
        break;
    }
    case KLKL_OP_READ: {
        long fd = lkl_sys_open(p, LKL_O_RDONLY, 0);
        if (fd < 0) { rep->result = (int32_t)fd; break; }
        uint64_t want = rq->len < cap ? rq->len : cap;
        r = lkl_sys_pread64(fd, out, want, (long)rq->off);
        lkl_sys_close(fd);
        rep->result = (int32_t)r;
        if (r > 0) dlen = (uint64_t)r;
        break;
    }
    case KLKL_OP_WRITE: {
        int app = (rq->flags & KLKL_WRITE_APPEND) != 0;
        long fd = lkl_sys_open(p, LKL_O_WRONLY | (app ? LKL_O_APPEND : 0), 0);
        if (fd < 0) { rep->result = (int32_t)fd; break; }
        if (app) {
            r = lkl_sys_write(fd, wdata, rq->len);
            if (r >= 0) {
                long end = lkl_sys_lseek(fd, 0, LKL_SEEK_END);
                if (end >= 0) rep->off = (uint64_t)end;
            }
        } else {
            r = lkl_sys_pwrite64(fd, wdata, rq->len, (long)rq->off);
        }
        lkl_sys_close(fd);
        rep->result = (int32_t)r;
        break;
    }
    case KLKL_OP_CREATE: {
        int fl = LKL_O_WRONLY | LKL_O_CREAT;
        if (rq->flags & 1) fl |= LKL_O_EXCL;
        if (rq->flags & 2) fl |= LKL_O_TRUNC;
        long fd = lkl_sys_open(p, fl, rq->mode & 07777);
        rep->result = fd < 0 ? (int32_t)fd : 0;
        if (fd >= 0) lkl_sys_close(fd);
        break;
    }
    case KLKL_OP_OPEN: {
        // the caller's open(2) as the real kernel does it; the fd is closed again
        // (every later request names the path)
        int fl = (int)rq->flags & ~(LKL_O_CLOEXEC | LKL_O_NONBLOCK | LKL_O_NOCTTY);
        if (!g_rw && ((fl & LKL_O_ACCMODE) != LKL_O_RDONLY || (fl & (LKL_O_CREAT | LKL_O_TRUNC)))) { rep->result = -LKL_EROFS; break; }
        long fd = lkl_sys_open(p, fl, rq->mode & 07777);
        if (fd < 0) { rep->result = (int32_t)fd; break; }
        struct lkl_stat st;
        r = lkl_sys_fstat(fd, &st);
        lkl_sys_close(fd);
        if (r < 0) { rep->result = (int32_t)r; break; }
        if (cap < sizeof(struct KlklStat)) { rep->result = -LKL_EINVAL; break; }
        stat_to_wire(&st, (struct KlklStat*)out);
        dlen = sizeof(struct KlklStat);
        rep->result = 0;
        break;
    }
    case KLKL_OP_MKDIR:    rep->result = (int32_t)lkl_sys_mkdir(p, rq->mode & 07777); break;
    case KLKL_OP_UNLINK:   rep->result = (int32_t)lkl_sys_unlink(p); break;
    case KLKL_OP_RMDIR:    rep->result = (int32_t)lkl_sys_rmdir(p); break;
    case KLKL_OP_RENAME:
        e = full_path(rq->path2, p2, sizeof(p2));
        rep->result = e ? e : (int32_t)lkl_sys_rename(p, p2);
        break;
    case KLKL_OP_TRUNCATE: rep->result = (int32_t)lkl_sys_truncate(p, (long)rq->off); break;
    case KLKL_OP_FSYNC: {
        long fd = lkl_sys_open(p, LKL_O_RDONLY, 0);
        if (fd < 0) { rep->result = (int32_t)fd; break; }
        rep->result = (int32_t)lkl_sys_fsync(fd);
        lkl_sys_close(fd);
        break;
    }
    case KLKL_OP_STATFS: {
        struct lkl_statfs sf;
        r = lkl_sys_statfs(g_mnt, &sf);
        if (r < 0) { rep->result = (int32_t)r; break; }
        struct KlklStatfs* w = (struct KlklStatfs*)out;
        memset(w, 0, sizeof(*w));
        w->bsize = sf.f_bsize; w->blocks = sf.f_blocks; w->bfree = sf.f_bfree; w->bavail = sf.f_bavail;
        w->files = sf.f_files; w->ffree = sf.f_ffree; w->namelen = sf.f_namelen; w->fstype_magic = sf.f_type;
        dlen = sizeof(*w);
        rep->result = 0;
        break;
    }
    case KLKL_OP_READLINK:
        r = lkl_sys_readlink(p, out, cap);
        rep->result = (int32_t)r;
        if (r > 0) dlen = (uint64_t)r;
        break;
    default:
        rep->result = -LKL_ENOSYS;
    }
    rep->dlen = dlen;
    if (g_verbose) fprintf(stderr, "klkl: op=%u %s -> %d\n", rq->op, rq->path, rep->result);
    return dlen;
}

// server workers
static void* worker(void* arg) {
    (void)arg;
    struct KlklRequest* rq = malloc(sizeof(*rq));
    void* wdata = malloc(KLKL_MAX_DATA);
    void* out = malloc(KLKL_MAX_DATA);
    if (!rq || !wdata || !out) die("out of memory");
    for (;;) {
        struct KlklGet g = { (uint64_t)(uintptr_t)rq, (uint64_t)(uintptr_t)wdata, KLKL_MAX_DATA };
        if (g_stop) break;
        int r = ioctl(g_kfd, KLKL_IOC_GET, &g);
        if (r < 0) {
            if (g_stop) break;
            if (errno == EINTR || errno == EAGAIN) continue;
            if (errno == ENODEV || errno == EBADF) break;   // mount gone
            perror("klkl: get"); break;
        }
        struct KlklReply rep;
        pthread_rwlock_rdlock(&g_up);
        handle(rq, wdata, &rep, out, KLKL_MAX_DATA);
        pthread_rwlock_unlock(&g_up);
        struct KlklPut pt = { (uint64_t)(uintptr_t)&rep, (uint64_t)(uintptr_t)out };
        if (ioctl(g_kfd, KLKL_IOC_PUT, &pt) < 0 && errno != ENOENT) perror("klkl: put");
    }
    return NULL;
}

// partitions
static int get_parts(struct KlklPart* parts, int max) {
    int fd = open("/dev/klkl", O_RDWR);
    if (fd < 0) return -errno;
    struct KlklGet g = { 0, (uint64_t)(uintptr_t)parts, (uint64_t)(sizeof(*parts) * max) };
    int n = ioctl(fd, KLKL_IOC_PARTS, &g);
    int err = errno;
    close(fd);
    return n < 0 ? -err : n;
}

static const char* type_name(const uint8_t* g) {
    // gpt type guids (on-disk little-endian byte order)
    static const uint8_t basic[16] = {0xA2,0xA0,0xD0,0xEB,0xE5,0xB9,0x33,0x44,0x87,0xC0,0x68,0xB6,0xB7,0x26,0x99,0xC7};
    static const uint8_t linux_[16] = {0xAF,0x3D,0xC6,0x0F,0x83,0x84,0x72,0x47,0x8E,0x79,0x3D,0x69,0xD8,0x47,0x7D,0xE4};
    static const uint8_t esp[16]   = {0x28,0x73,0x2A,0xC1,0x1F,0xF8,0xD2,0x11,0xBA,0x4B,0x00,0xA0,0xC9,0x3E,0xC9,0x3B};
    static const uint8_t msr[16]   = {0x16,0xE3,0xC9,0xE3,0x5C,0x0B,0xB8,0x4D,0x81,0x7D,0xF9,0x2D,0xF0,0x02,0x15,0xAE};
    static const uint8_t winre[16] = {0xA4,0xBB,0x94,0xDE,0xD1,0x06,0x40,0x4D,0xA1,0x6A,0xBF,0xD5,0x01,0x79,0xD6,0xAC};
    if (!memcmp(g, basic, 16)) return "basic-data";
    if (!memcmp(g, linux_, 16)) return "linux";
    if (!memcmp(g, esp, 16)) return "esp";
    if (!memcmp(g, msr, 16)) return "msr";
    if (!memcmp(g, winre, 16)) return "win-recovery";
    return "other";
}

static int cmd_list(void) {
    struct KlklPart parts[64];
    int n = get_parts(parts, 64);
    if (n < 0) { fprintf(stderr, "klkl: /dev/klkl: %s\n", strerror(-n)); return 1; }
    printf("%-12s %-14s %10s  %-24s %s\n", "DEVICE", "TYPE", "SIZE MB", "LABEL", "STATE");
    for (int i = 0; i < n; i++) {
        const char* st = (parts[i].flags & KLKL_PART_MOUNTED) ? ((parts[i].flags & KLKL_PART_ALLOWED) ? "mounted, writes allowed" : "mounted") :
                         (parts[i].flags & KLKL_PART_KURONO) ? "kurono (never)" :
                         (parts[i].flags & KLKL_PART_INUSE) ? "in use by My Linux (refused)" :
                         (parts[i].flags & KLKL_PART_PROTECTED) ? "linux install (read-only)" :
                         (parts[i].flags & KLKL_PART_ALLOWED) ? "writes allowed" :
                         (parts[i].flags & KLKL_PART_ESP) ? "esp" : "ok";
        printf("/dev/%-7s %-14s %10llu  %-24s %s\n", parts[i].name, type_name(parts[i].type_guid),
               (unsigned long long)(parts[i].size_bytes >> 20), parts[i].label, st);
    }
    return 0;
}

// DEV may be /dev/NAME, NAME or a gpt label; image files pass through
static int resolve_dev(const char* arg, char* dev, size_t cap, uint32_t* flags, char* label, size_t lcap) {
    *flags = 0;
    if (arg[0] == '/' && strncmp(arg, "/dev/", 5) != 0) {   // an image file
        snprintf(dev, cap, "%s", arg);
        if (label && !label[0]) { const char* b = strrchr(arg, '/'); snprintf(label, lcap, "%s", b ? b + 1 : arg); }
        return 0;
    }
    struct KlklPart parts[64];
    int n = get_parts(parts, 64);
    if (n < 0) return n;
    const char* nm = strncmp(arg, "/dev/", 5) == 0 ? arg + 5 : arg;
    for (int i = 0; i < n; i++) {
        if (strcmp(parts[i].name, nm) && strcmp(parts[i].label, nm)) continue;
        snprintf(dev, cap, "/dev/%s", parts[i].name);
        *flags = parts[i].flags;
        if (label && !label[0]) snprintf(label, lcap, "%s", parts[i].label[0] ? parts[i].label : parts[i].name);
        return 0;
    }
    return -ENOENT;
}

// lkl bring-up
static struct lkl_disk g_disk;
static unsigned int g_disk_id;
static char g_fs[16];

static int lkl_up(const char* dev, const char* fstype, int rw, char* used_fs, size_t ufcap) {
    g_disk.fd = open(dev, rw ? O_RDWR : O_RDONLY);
    if (g_disk.fd < 0) { why("open %s: %s", dev, strerror(errno)); return -1; }
    {
        static uint8_t bs[4096] __attribute__((aligned(4096)));
        if (pread(g_disk.fd, bs, sizeof(bs), 0) == sizeof(bs) && !memcmp(bs + 3, "-FVE-FS-", 8)) {
            why("%s is encrypted with BitLocker, it cannot be read", dev);
            return -1;
        }
    }
    g_disk.ops = NULL;
    if (!g_verbose) lkl_host_ops.print = NULL;
    long r = lkl_init(&lkl_host_ops);
    if (r < 0) { fprintf(stderr, "klkl: lkl_init: %s\n", lkl_strerror(r)); return -1; }
    r = lkl_disk_add(&g_disk);
    if (r < 0) { fprintf(stderr, "klkl: disk: %s\n", lkl_strerror(r)); return -1; }
    unsigned int disk_id = (unsigned int)r;
    r = lkl_start_kernel("mem=128M");
    if (r < 0) { fprintf(stderr, "klkl: kernel: %s\n", lkl_strerror(r)); return -1; }
    {   // the library's clock starts at 0: give it Kurono's, or every file is from 1970
        struct timespec now;
        clock_gettime(CLOCK_REALTIME, &now);
        struct __lkl__kernel_timespec lt = { now.tv_sec, now.tv_nsec };
        lkl_sys_clock_settime(LKL_CLOCK_REALTIME, &lt);
    }
    // always mount read-only first: the hibernation check reads the volume
    // before anything could be written
    const char* one[2] = { fstype, NULL };
    const char** list = fstype ? one : g_try_fs;
    for (int i = 0; list[i]; i++) {
        const char* opts = !strcmp(list[i], "vfat") || !strcmp(list[i], "exfat") ? "iocharset=utf8" : NULL;
        // read-only must not need a write: a log that is not replayed is left alone
        if (!rw) {
            if (!strcmp(list[i], "ext4")) opts = "noload";
            else if (!strcmp(list[i], "xfs")) opts = "norecovery";
            else if (!strcmp(list[i], "btrfs")) opts = "rescue=nologreplay";
        }
        r = lkl_mount_dev(disk_id, 0, list[i], LKL_MS_RDONLY, opts, g_mnt, sizeof(g_mnt));
        if (r == 0) { snprintf(used_fs, ufcap, "%s", list[i]); snprintf(g_fs, sizeof(g_fs), "%s", list[i]); break; }
    }
    if (r) { why("%s could not be mounted (%s)", dev, lkl_strerror(r)); return -1; }
    if (!rw) return 0;
    if (!strcmp(used_fs, "ntfs3")) {
        // windows fast startup / hibernation: the volume belongs to a sleeping
        // windows. writing it loses data on resume.
        char hp[128]; snprintf(hp, sizeof(hp), "%s/hiberfil.sys", g_mnt);
        long hf = lkl_sys_open(hp, LKL_O_RDONLY, 0);
        if (hf >= 0) {
            char sig[4] = {0};
            long n = lkl_sys_read(hf, sig, 4);
            lkl_sys_close(hf);
            if (n == 4 && (!strncasecmp(sig, "hibr", 4) || !strncasecmp(sig, "wake", 4))) {
                fprintf(stderr, "klkl: %s: Windows is hibernated or used Fast Startup (hiberfil.sys '%.4s'); refusing read-write. Shut Windows down fully (or turn off Fast Startup) and try again.\n", dev, sig);
                return -2;
            }
        }
    }
    g_disk_id = disk_id;
    return 0;   // still read-only: remount_rw() after the kernel registered the mount
}

// the read-write remount. only after KLKL_IOC_REGISTER: the kernel lets this
// server's writes past the foreign-partition list once its read-write mount is
// registered, and the remount already writes (the superblock).
static int remount_rw(const char* dev, const char* used_fs) {
    char dstr[] = "/dev/xxxxxxxx";
    snprintf(dstr, sizeof(dstr), "/dev/%08x", g_disk_id);
    long r = lkl_sys_mount(dstr, g_mnt, (char*)used_fs, LKL_MS_REMOUNT, NULL);
    if (r < 0) {   // ntfs3: dirty volume / log replay needed -> EINVAL; a refused write -> EIO
        fprintf(stderr, "klkl: %s: the %s driver refused read-write (%s)\n", dev, used_fs, lkl_strerror(r));
        return -1;
    }
    return 0;
}

static void lkl_down(void) {
    pthread_rwlock_wrlock(&g_up);   // no request runs during the teardown
    lkl_sys_sync();
    if (g_rw) {
        // read-only first, as upstream cptofs does: a plain umount left ext4's
        // journal needing recovery (fsck: orphan_present)
        char dstr[] = "/dev/xxxxxxxx";
        snprintf(dstr, sizeof(dstr), "/dev/%08x", g_disk_id);
        for (int i = 0; i < 20; i++) {
            long rr = lkl_sys_mount(dstr, g_mnt, (char*)g_fs, LKL_MS_RDONLY | LKL_MS_REMOUNT, NULL);
            if (rr == 0) break;
            if (rr != -LKL_EBUSY) { fprintf(stderr, "klkl: remount read-only: %s\n", lkl_strerror(rr)); break; }
            struct __lkl__kernel_timespec ts = { 0, 100000000 };
            lkl_sys_nanosleep(&ts, NULL);
        }
    }
    long r = lkl_sys_umount(g_mnt, 0);
    if (r < 0) fprintf(stderr, "klkl: umount: %s\n", lkl_strerror(r));
    lkl_sys_halt();
    lkl_cleanup();
    fsync(g_disk.fd);   // the device's write cache
    close(g_disk.fd);
}

// commands
static int cmd_ls(const char* devarg, const char* path, const char* fstype) {
    char dev[300], label[64] = {0}, fs[16] = {0}; uint32_t fl = 0;
    if (resolve_dev(devarg, dev, sizeof(dev), &fl, label, sizeof(label)) < 0) snprintf(dev, sizeof(dev), "%s", devarg);
    if (fl & (KLKL_PART_KURONO | KLKL_PART_INUSE)) { fprintf(stderr, "klkl: %s is refused\n", dev); return 1; }
    if (lkl_up(dev, fstype, 0, fs, sizeof(fs)) < 0) return 1;
    struct KlklRequest rq; memset(&rq, 0, sizeof(rq));
    rq.op = KLKL_OP_READDIR; snprintf(rq.path, sizeof(rq.path), "%s", path ? path : "/");
    static uint8_t out[KLKL_MAX_DATA];
    struct KlklReply rep;
    printf("%s (%s):\n", dev, fs);
    do {
        handle(&rq, NULL, &rep, out, sizeof(out));
        if (rep.result < 0) { fprintf(stderr, "klkl: %s\n", lkl_strerror(rep.result)); break; }
        for (uint64_t o = 0; o < rep.dlen; ) {
            struct KlklDirent* d = (struct KlklDirent*)(out + o);
            struct KlklRequest sq = rq; struct KlklReply sr; uint8_t sb[sizeof(struct KlklStat)];
            sq.op = KLKL_OP_GETATTR;
            snprintf(sq.path, sizeof(sq.path), "%s%s%s", rq.path, rq.path[strlen(rq.path) - 1] == '/' ? "" : "/", d->name);
            handle(&sq, NULL, &sr, sb, sizeof(sb));
            struct KlklStat* st = (struct KlklStat*)sb;
            printf("  %06o %12llu  %s\n", sr.result == 0 ? st->mode : 0, sr.result == 0 ? (unsigned long long)st->size : 0ull, d->name);
            o += d->reclen;
        }
        rq.off = rep.off;
    } while (rep.off);
    lkl_down();
    return 0;
}

static int cmd_mount(const char* devarg, const char* fstype, const char* label_arg, int rw, int workers) {
    char dev[300], label[KLKL_LABEL_MAX] = {0}, fs[16] = {0}; uint32_t fl = 0;
    if (label_arg) snprintf(label, sizeof(label), "%s", label_arg);
    int r = resolve_dev(devarg, dev, sizeof(dev), &fl, label, sizeof(label));
    if (r < 0) { fprintf(stderr, "klkl: %s: %s\n", devarg, strerror(-r)); return 1; }
    if (fl & KLKL_PART_KURONO) { fprintf(stderr, "klkl: %s is the KURONO partition; never served through LKL\n", dev); return 1; }
    if ((fl & KLKL_PART_INUSE) && rw) {
        fprintf(stderr, "klkl: %s is running as My Linux and being written by it; mount it read-only, not read-write\n", dev);
        return 1;
    }
    for (char* c = label; *c; c++) if (*c == '/' || *c == ' ') *c = '_';
    if (rw && !(fl & KLKL_PART_ALLOWED) && !strncmp(dev, "/dev/", 5)) {
        fprintf(stderr, "klkl: %s is not allowed to be written; run `klkl allow %s` first\n", dev, dev + 5);
        return 1;
    }
    g_rw = rw;
    if (lkl_up(dev, fstype, rw, fs, sizeof(fs)) < 0) return 1;
    if (!label_arg && !strncmp(dev, "/dev/", 5)) {   // the volume's label, else the device name
        char vl[128];
        fs_label(g_disk.fd, vl, sizeof(vl));
        snprintf(label, sizeof(label), "%s", vl[0] ? vl : dev + 5);
        if (strlen(vl) >= sizeof(label)) {   // do not cut a utf-8 letter in half
            int n = (int)sizeof(label) - 1;
            while (n > 0 && ((unsigned char)vl[n] & 0xC0) == 0x80) n--;
            label[n] = 0;
        }
        for (char* c = label; *c; c++) if (*c == '/' || *c == ' ' || (unsigned char)*c < 32) *c = '_';
        if (!strcmp(label, ".") || !strcmp(label, "..")) snprintf(label, sizeof(label), "%s", dev + 5);
    }
    if (rw && !strcmp(fs, "ntfs3")) {   // windows volumes stay read-only.
        fprintf(stderr, "klkl: %s is NTFS: read-write is not supported yet, mount it read-only\n", dev);
        lkl_down();
        return 1;
    }
    struct sigaction sa; memset(&sa, 0, sizeof(sa)); sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL); sigaction(SIGINT, &sa, NULL); sigaction(SIGHUP, &sa, NULL);
    g_kfd = open("/dev/klkl", O_RDWR);
    if (g_kfd < 0) { fprintf(stderr, "klkl: /dev/klkl: %s\n", strerror(errno)); lkl_down(); return 1; }
    struct KlklRegister reg; memset(&reg, 0, sizeof(reg));
    snprintf(reg.label, sizeof(reg.label), "%s", label);
    reg.flags = rw ? KLKL_MNT_RW : 0; reg.version = KLKL_VERSION;
    snprintf(reg.device, sizeof(reg.device), "%s", dev); snprintf(reg.fstype, sizeof(reg.fstype), "%s", fs);
    reg.blkfd = strncmp(dev, "/dev/", 5) == 0 ? g_disk.fd : -1;   // the kernel binds the mount to this partition
    int reg_rc = ioctl(g_kfd, KLKL_IOC_REGISTER, &reg);
    if (reg_rc < 0 && errno == EBUSY && !strncmp(dev, "/dev/", 5)) {   // two volumes with one label
        snprintf(label, sizeof(label), "%s", dev + 5);
        snprintf(reg.label, sizeof(reg.label), "%s", label);
        reg_rc = ioctl(g_kfd, KLKL_IOC_REGISTER, &reg);
    }
    if (reg_rc < 0) {
        int e = errno;
        fprintf(stderr, "klkl: register /mnt/%s: %s%s\n", label, strerror(e),
                e == EACCES ? (rw ? " (not allowed: klkl allow, or a Kurono partition)" : " (a Kurono partition)") :
                e == EBUSY ? " (in use: My Linux runs it, or the label is taken)" :
                e == EPROTO ? " (protocol mismatch: rebuild KLKL.ELF for this kernel)" : "");
        lkl_down(); return 1;
    }
    if (rw && remount_rw(dev, fs) < 0) { lkl_down(); close(g_kfd); return 1; }
    printf("klkl: %s (%s) on /mnt/%s %s\n", dev, fs, label, rw ? "read-write" : "read-only");
    fflush(stdout);
    if (workers < 1) workers = 1;
    if (workers > 8) workers = 8;
    pthread_t th[8];
    for (int i = 1; i < workers; i++) pthread_create(&th[i], NULL, worker, NULL);
    worker(NULL);   // returns on SIGTERM / klkl umount, or when the mount is gone
    lkl_down();
    close(g_kfd);   // the kernel drops /mnt/<label>
    printf("klkl: /mnt/%s flushed and unmounted\n", label);
    fflush(stdout);
    return 0;
}

static int name_ioctl(unsigned long cmd, const char* name) {
    int fd = open("/dev/klkl", O_RDWR);
    if (fd < 0) { fprintf(stderr, "klkl: /dev/klkl: %s\n", strerror(errno)); return 1; }
    struct KlklName kn; memset(&kn, 0, sizeof(kn));
    snprintf(kn.name, sizeof(kn.name), "%s", strncmp(name, "/dev/", 5) ? name : name + 5);
    int r = ioctl(fd, cmd, &kn);
    int e = errno;
    close(fd);
    if (r < 0) { fprintf(stderr, "klkl: %s: %s\n", name, strerror(e)); return 1; }
    return 0;
}

static int cmd_umount(const char* label) {
    if (name_ioctl(KLKL_IOC_UMOUNT, label)) return 1;
    char p[96]; snprintf(p, sizeof(p), "/mnt/%s", label);
    struct stat st;
    for (int i = 0; i < 300; i++) {   // the server flushes, unmounts and drops the mount point
        if (stat(p, &st) != 0) { printf("klkl: /mnt/%s unmounted\n", label); return 0; }
        usleep(100000);
    }
    fprintf(stderr, "klkl: /mnt/%s still there after 30 s\n", label);
    return 1;
}

// ask the desktop to show PATH in the Files app (the kui launch socket)
static int cmd_open(const char* path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) { perror("klkl: socket"); return 1; }
    struct sockaddr_un sa; memset(&sa, 0, sizeof(sa)); sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", KUI_LAUNCH_PATH);
    if (connect(fd, (struct sockaddr*)&sa, sizeof(sa)) < 0) { perror("klkl: the desktop"); close(fd); return 1; }
    struct KuiLaunchMsg m; memset(&m, 0, sizeof(m));
    m.magic = KUI_LAUNCH_MAGIC; m.kind = KUI_LAUNCH_APP;
    snprintf(m.name, sizeof(m.name), "files"); m.name_len = 5;
    snprintf(m.arg, sizeof(m.arg), "%s", path); m.arg_len = (uint32_t)strlen(m.arg);
    if (send(fd, &m, sizeof(m), MSG_NOSIGNAL) != (ssize_t)sizeof(m)) { perror("klkl: send"); close(fd); return 1; }
    struct KuiLaunchReply rp; memset(&rp, 0, sizeof(rp));
    ssize_t n = recv(fd, &rp, sizeof(rp), 0);
    close(fd);
    if (n < (ssize_t)sizeof(rp.magic) + 4 || !rp.ok) { fprintf(stderr, "klkl: Files: %.64s\n", rp.why); return 1; }
    return 0;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: klkl list | mount DEV [-t FS] [-n LABEL] [--rw] [-w N] | umount LABEL | allow DEV | deny DEV | open PATH | ls DEV [PATH] [-t FS]\n");
        return 2;
    }
    const char* fstype = NULL; const char* label = NULL; int rw = 0, workers = 2;
    const char* pos[3] = {0}; int np = 0;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "-t") && i + 1 < argc) fstype = argv[++i];
        else if (!strcmp(argv[i], "-n") && i + 1 < argc) label = argv[++i];
        else if (!strcmp(argv[i], "-w") && i + 1 < argc) workers = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--rw")) rw = 1;
        else if (!strcmp(argv[i], "--status") && i + 1 < argc) g_status = argv[++i];
        else if (!strcmp(argv[i], "-v")) g_verbose = 1;
        else if (np < 3) pos[np++] = argv[i];
    }
    if (!strcmp(argv[1], "list")) return cmd_list();
    if (!strcmp(argv[1], "allow") && np >= 1) return name_ioctl(KLKL_IOC_ALLOW, pos[0]);
    if (!strcmp(argv[1], "deny") && np >= 1) return name_ioctl(KLKL_IOC_DENY, pos[0]);
    if (!strcmp(argv[1], "umount") && np >= 1) return cmd_umount(pos[0]);
    if (!strcmp(argv[1], "open") && np >= 1) return cmd_open(pos[0]);
    if (!strcmp(argv[1], "ls") && np >= 1) return cmd_ls(pos[0], pos[1], fstype);
    if (!strcmp(argv[1], "mount") && np >= 1) return cmd_mount(pos[0], fstype, label, rw, workers);
    fprintf(stderr, "klkl: unknown command\n");
    return 2;
}
