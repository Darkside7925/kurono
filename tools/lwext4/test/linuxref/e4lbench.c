/* e4lbench - the src/fs/ext4_bench.cpp workload, run by a real Linux kernel.
    *
    *  Static musl binary, meant to run as (or from) an initramfs /init on a fresh
    *  ext4 image attached as an AHCI disk or an NVMe namespace. It mounts nothing
    *  itself: the image is already mounted at --dir's volume, and it works in a
    *  directory under that mount. Every phase prints the same [EXT4BENCH] lines
    *  the Kurono bench prints so the two can be read side by side, plus a `dev`
    *  line per phase taken from /sys/block/<dev>/stat (real I/O counts, with
    *  merges folded in, and the device-busy ms), and a split line for the phases
    *  where the write and the fsync are timed apart.
    *
    *  See tools/lwext4/test/linuxref/README in NOTES-linuxref.md. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <dirent.h>
#include <sys/ioctl.h>
#include <sys/utsname.h>
#include <sys/statvfs.h>
#include <linux/fiemap.h>
#include <linux/fs.h>

#define SEQ_BYTES (32u * 1024u * 1024u)
#define SMALL_N 512
#define SMALL_BYTES 512
#define RAND_N 2000
#define RAW_RAND_N 2000
#define RAW_RAND_WN 500

static const char *g_dir = "/mnt/e4bench";   /* the bench directory */
static char g_dev[64] = "/dev/sda";          /* the block device behind the mount */
static char g_bdev[64] = "sda";              /* its name under /sys/block */
static int g_raw_only;
static uint8_t *g_payload, *g_rbuf;

/* ---- counters and formatting (same shapes as the Kurono bench) ---- */

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static double mbps(uint64_t bytes, uint64_t us)
{
    if (!us) us = 1;
    return (double)bytes / (double)us;
}

struct devst {
    uint64_t rd, rdsect, wr, wrsect, rticks, wticks, ioticks;
};
static int dev_stat(struct devst *d)
{
    char p[160];
    FILE *f;
    unsigned long long v[12];
    int n;
    memset(d, 0, sizeof(*d));
    snprintf(p, sizeof(p), "/sys/block/%s/stat", g_bdev);
    f = fopen(p, "r");
    if (!f) return -1;
    n = (int)fscanf(f, "%llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu",
                    &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8], &v[9], &v[10], &v[11]);
    fclose(f);
    if (n < 11) return -1;
    d->rd = v[0]; d->rdsect = v[2]; d->rticks = v[3];
    d->wr = v[4]; d->wrsect = v[6]; d->wticks = v[7];
    d->ioticks = v[9];
    return 0;
}

static uint64_t g_dt0;
static struct devst g_mark;

static void mark(void)
{
    dev_stat(&g_mark);
    g_dt0 = now_us();
}

static void dev_report(const char *phase)
{
    struct devst d;
    uint64_t wall = now_us() - g_dt0;
    dev_stat(&d);
    printf("[EXT4BENCH] dev %s: rd=%llu/%lluKB/%lluus wr=%llu/%lluKB/%lluus rmw=0 wall=%lluus dev%%=%llu\n",
           phase,
           (unsigned long long)(d.rd - g_mark.rd),
           (unsigned long long)((d.rdsect - g_mark.rdsect) * 512ull / 1024ull),
           (unsigned long long)((d.rticks - g_mark.rticks) * 1000ull),
           (unsigned long long)(d.wr - g_mark.wr),
           (unsigned long long)((d.wrsect - g_mark.wrsect) * 512ull / 1024ull),
           (unsigned long long)((d.wticks - g_mark.wticks) * 1000ull),
           (unsigned long long)wall,
           (unsigned long long)(wall ? (d.ioticks - g_mark.ioticks) * 1000ull * 100ull / wall : 0));
    fflush(stdout);
}

static void split_report(const char *phase, uint64_t w_us, uint64_t s_us)
{
    printf("[EXT4BENCH] split %s: write=%lluus fsync=%lluus\n", phase,
           (unsigned long long)w_us, (unsigned long long)s_us);
    fflush(stdout);
}

static void drop_caches(void)
{
    int fd;
    sync();
    fd = open("/proc/sys/vm/drop_caches", O_WRONLY);
    if (fd >= 0) {
        if (write(fd, "3", 1) != 1) { /* older kernels: fall through */ }
        close(fd);
    }
}

static void name_n(char *path, const char *pre, int v)
{
    int p = 0, k, dl = 0;
    char d[8];
    for (k = 0; pre[k]; k++) path[p++] = pre[k];
    if (v == 0) d[dl++] = '0';
    while (v) { d[dl++] = (char)('0' + v % 10); v /= 10; }
    for (k = dl - 1; k >= 0; k--) path[p++] = d[k];
    path[p] = 0;
}

/* name_n() writes the digits after the prefix */
static void join(char *out, size_t cap, const char *dir, const char *name)
{
    size_t dl = strlen(dir), nl = strlen(name);
    if (dl + nl + 2 > cap) { out[0] = 0; return; }
    memcpy(out, dir, dl);
    out[dl] = '/';
    memcpy(out + dl + 1, name, nl + 1);
}

static long read_file_into(const char *p, void *buf, uint32_t len)
{
    int fd = open(p, O_RDONLY);
    long got = 0;
    if (fd < 0) return -1;
    while (got < (long)len) {
        ssize_t r = read(fd, (char *)buf + got, (size_t)((long)len - got));
        if (r <= 0) break;
        got += (long)r;
    }
    close(fd);
    return got;
}

/* ---- raw device passes (O_DIRECT, no file system in the way) ---- */

static uint8_t *g_align;     /* aligned copy of the extent as read raw */

static void raw_pass(int fd, uint64_t off, uint32_t len, uint32_t chunk, int write)
{
    uint64_t t0, t1;
    uint32_t done = 0;
    t0 = now_us();
    while (done < len) {
        uint32_t n = (len - done) < chunk ? (len - done) : chunk;
        ssize_t r;
        if (write) r = pwrite(fd, g_align + done, n, (off_t)(off + done));
        else       r = pread(fd, g_align + done, n, (off_t)(off + done));
        if (r != (ssize_t)n) {
            printf("[EXT4BENCH] raw %s %uK chunks: FAIL (rc=%zd errno=%d)\n",
                   write ? "write" : "read", chunk / 1024, r, errno);
            fflush(stdout);
            return;
        }
        done += n;
    }
    t1 = now_us();
    printf("[EXT4BENCH] raw %s %uK chunks: %.3f MB/s\n", write ? "write" : "read",
           chunk / 1024, mbps(len, t1 - t0));
    fflush(stdout);
}

static int raw_phase(const char *seqpath)
{
    int fd, ddev;
    /* linux/fiemap.h's struct fiemap ends in a flexible array, so declare the
     * request with its own room for the extents we ask for */
    struct {
        __u64 fm_start, fm_length;
        __u32 fm_flags, fm_mapped_extents, fm_extent_count, fm_reserved;
        struct fiemap_extent fe[8];
    } u;
    uint64_t roff;
    uint32_t rlen;
    static const uint32_t chunks[3] = { 64u * 1024u, 1024u * 1024u, 8u * 1024u * 1024u };
    int c;
    uint32_t rng = 0x9E3779B9u;
    uint32_t nblk, b;
    uint64_t q0, q1;
    int i, ok = 1;

    fd = open(seqpath, O_RDONLY);
    if (fd < 0) return -1;
    memset(&u, 0, sizeof(u));
    u.fm_start = 0;
    u.fm_length = ~0ull;
    u.fm_extent_count = 8;
    if (ioctl(fd, FS_IOC_FIEMAP, &u) < 0 || u.fm_mapped_extents < 1) {
        close(fd);
        printf("[EXT4BENCH] raw extent: none (fiemap failed, errno=%d)\n", errno);
        fflush(stdout);
        return -1;
    }
    close(fd);
    roff = u.fe[0].fe_physical;
    rlen = (uint32_t)u.fe[0].fe_length;
    if (rlen > SEQ_BYTES) rlen = SEQ_BYTES;
    printf("[EXT4BENCH] raw extent: %u KB at volume block %llu (device byte %llu)\n",
           rlen / 1024, (unsigned long long)(roff / 4096u), (unsigned long long)roff);
    fflush(stdout);

    ddev = open(g_dev, O_RDWR | O_DIRECT);
    if (ddev < 0) {
        printf("[EXT4BENCH] raw: open %s O_DIRECT failed errno=%d\n", g_dev, errno);
        fflush(stdout);
        return -1;
    }
    /* read the extent raw (this is also the source for the write passes); each
     * pass gets a device line so a slow one can be told from a slow device */
    for (c = 0; c < 3; c++) {
        char ph[32];
        snprintf(ph, sizeof(ph), "raw read %uK", chunks[c] / 1024);
        mark();
        raw_pass(ddev, roff, rlen, chunks[c], 0);
        dev_report(ph);
    }
    for (c = 0; c < 3; c++) {
        char ph[32];
        snprintf(ph, sizeof(ph), "raw write %uK", chunks[c] / 1024);
        mark();
        raw_pass(ddev, roff, rlen, chunks[c], 1);
        dev_report(ph);
    }

    /* 4 KB random reads / writes inside the extent; the writes put the file's
     * own bytes back */
    nblk = rlen / 4096u;
    mark();
    q0 = now_us();
    for (i = 0; i < RAW_RAND_N && ok && nblk; i++) {
        ssize_t r;
        rng = rng * 1103515245u + 12345u;
        b = (rng >> 8) % nblk;
        r = pread(ddev, g_align + (uint64_t)b * 4096u, 4096u, (off_t)(roff + (uint64_t)b * 4096u));
        if (r != 4096) ok = 0;
    }
    q1 = now_us();
    printf("[EXT4BENCH] raw 4K random read: %llu IOPS (%llu us/op%s)\n",
           (unsigned long long)((uint64_t)RAW_RAND_N * 1000000ull / (q1 - q0 ? q1 - q0 : 1)),
           (unsigned long long)((q1 - q0) / RAW_RAND_N), ok ? "" : ", FAIL");
    dev_report("raw 4K random read");
    fflush(stdout);
    mark();
    q0 = now_us();
    for (i = 0; i < RAW_RAND_WN && ok && nblk; i++) {
        ssize_t r;
        rng = rng * 1103515245u + 12345u;
        b = (rng >> 8) % nblk;
        r = pwrite(ddev, g_align + (uint64_t)b * 4096u, 4096u, (off_t)(roff + (uint64_t)b * 4096u));
        if (r != 4096) ok = 0;
    }
    q1 = now_us();
    printf("[EXT4BENCH] raw 4K random write: %llu IOPS (%llu us/op%s)\n",
           (unsigned long long)((uint64_t)RAW_RAND_WN * 1000000ull / (q1 - q0 ? q1 - q0 : 1)),
           (unsigned long long)((q1 - q0) / RAW_RAND_WN), ok ? "" : ", FAIL");
    dev_report("raw 4K random write");
    fflush(stdout);
    fsync(ddev);
    close(ddev);
    return ok ? 0 : -1;
}

/* ---- the phases ---- */

int main(int argc, char **argv)
{
    char seq[256], fdp[256], app[256], app2[256], path[512], sub[256], nm[32];
    uint8_t *small;
    int i, rc = 0, verify = 1;
    int wr, got;
    uint64_t w0, w1, t0, t1, u0, u1;
    struct utsname un;
    struct statvfs vfs;
    int fd, made, bad, seen;
    uint32_t rng;
    uint64_t q0, q1;
    DIR *dp;
    struct dirent *de;
    char list[700][64];
    int ne = 0;
    uint8_t rb[SMALL_BYTES];

    for (i = 1; i < argc; i++) {
        if (!strncmp(argv[i], "--dir=", 6)) g_dir = argv[i] + 6;
        else if (!strncmp(argv[i], "--dev=", 6)) {
            snprintf(g_dev, sizeof(g_dev), "%s", argv[i] + 6);
            snprintf(g_bdev, sizeof(g_bdev), "%s", strrchr(g_dev, '/') ? strrchr(g_dev, '/') + 1 : g_dev);
        } else if (!strcmp(argv[i], "--raw-only")) g_raw_only = 1;
        else {
            fprintf(stderr, "e4lbench: unknown arg %s\n", argv[i]);
            return 2;
        }
    }

    setvbuf(stdout, NULL, _IOLBF, 0);
    uname(&un);

    g_payload = aligned_alloc(4096, SEQ_BYTES);
    g_rbuf = aligned_alloc(4096, SEQ_BYTES);
    g_align = aligned_alloc(4096, SEQ_BYTES);
    if (!g_payload || !g_rbuf || !g_align) {
        printf("[EXT4BENCH] FAIL: alloc 3 x 32 MB\n");
        return 1;
    }
    for (i = 0; i < (int)SEQ_BYTES; i++) g_payload[i] = (uint8_t)((uint32_t)i * 2654435761u >> 24);

    mark();
    if (mkdir(g_dir, 0755) != 0 && errno != EEXIST) {
        printf("[EXT4BENCH] FAIL: mkdir %s errno=%d\n", g_dir, errno);
        return 1;
    }
    if (statvfs(g_dir, &vfs) != 0) {
        printf("[EXT4BENCH] FAIL: statvfs %s errno=%d\n", g_dir, errno);
        return 1;
    }
    printf("[EXT4BENCH] begin (linux %s %s, blksz=%lu, dev=%s, dir=%s%s)\n",
           un.release, un.machine, (unsigned long)vfs.f_bsize, g_dev, g_dir,
           g_raw_only ? ", raw-only" : "");
    fflush(stdout);
    if (!g_raw_only) dev_report("mkdir");

    snprintf(seq, sizeof(seq), "%s/seq.bin", g_dir);
    snprintf(fdp, sizeof(fdp), "%s/fd.bin", g_dir);
    snprintf(app, sizeof(app), "%s/app.log", g_dir);
    snprintf(app2, sizeof(app2), "%s/app2.log", g_dir);
    snprintf(sub, sizeof(sub), "%s/fs", g_dir);

    /* 32 MB sequential write: one write() then fsync */
    mark();
    fd = open(seq, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (fd < 0) { printf("[EXT4BENCH] FAIL: open %s errno=%d\n", seq, errno); return 1; }
    w0 = now_us();
    wr = 0;
    while (wr < (int)SEQ_BYTES) {
        ssize_t r = write(fd, g_payload + wr, SEQ_BYTES - (uint32_t)wr);
        if (r <= 0) break;
        wr += (int)r;
    }
    w1 = now_us();
    if (wr != (int)SEQ_BYTES) { printf("[EXT4BENCH] FAIL: seq write rc=%d\n", wr); return 1; }
    t0 = w1;
    fsync(fd);
    t1 = now_us();
    close(fd);
    printf("[EXT4BENCH] seq write: %.3f MB/s\n", mbps(SEQ_BYTES, t1 - w0));
    split_report("seq write", w1 - w0, t1 - t0);
    dev_report("seq write");

    if (g_raw_only) {
        rc = raw_phase(seq);
        mark();
        unlink(seq);
        dev_report("cleanup");
        printf("[EXT4BENCH] end\n");
        return rc ? 1 : 0;
    }

    /* 32 MB sequential read after dropping the page cache */
    drop_caches();
    mark();
    fd = open(seq, O_RDONLY);
    if (fd < 0) { printf("[EXT4BENCH] FAIL: reopen %s errno=%d\n", seq, errno); return 1; }
    w0 = now_us();
    got = 0;
    while (got < (int)SEQ_BYTES) {
        ssize_t r = read(fd, g_rbuf + got, SEQ_BYTES - (uint32_t)got);
        if (r <= 0) break;
        got += (int)r;
    }
    w1 = now_us();
    close(fd);
    verify = (got == (int)SEQ_BYTES);
    if (verify) verify = memcmp(g_rbuf, g_payload, SEQ_BYTES) == 0;
    printf("[EXT4BENCH] seq read: %.3f MB/s\n", mbps((uint32_t)got, w1 - w0));
    dev_report("seq read");
    printf("[EXT4BENCH] seq read verify=%s\n", verify ? "OK" : "MISMATCH");
    fflush(stdout);

    /* the raw device under that file */
    if (raw_phase(seq) != 0) verify = 0;
    drop_caches();
    got = (int)read_file_into(seq, g_rbuf, SEQ_BYTES);
    {
        int v2 = (got == (int)SEQ_BYTES) && memcmp(g_rbuf, g_payload, SEQ_BYTES) == 0;
        printf("[EXT4BENCH] raw rewrite verify=%s\n", v2 ? "OK" : "MISMATCH");
        fflush(stdout);
        verify = verify && v2;
    }

    free(g_rbuf); g_rbuf = NULL;

    /* the same bytes through an fd: 32 x 1 MiB + fsync, then 128 KiB reads */
    mark();
    fd = open(fdp, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (fd < 0) { printf("[EXT4BENCH] FAIL: open %s errno=%d\n", fdp, errno); return 1; }
    w0 = now_us();
    wr = 0;
    for (i = 0; i < 32; i++) {
        ssize_t r = write(fd, g_payload + (uint32_t)i * 1024u * 1024u, 1024u * 1024u);
        if (r != 1024 * 1024) break;
        wr += (int)r;
    }
    w1 = now_us();
    t0 = w1;
    fsync(fd);
    t1 = now_us();
    close(fd);
    printf("[EXT4BENCH] fd write 1M: %.3f MB/s\n", mbps((uint32_t)wr, t1 - w0));
    split_report("fd write", w1 - w0, t1 - t0);
    dev_report("fd write");

    drop_caches();
    mark();
    fd = open(fdp, O_RDONLY);
    if (fd < 0) { printf("[EXT4BENCH] FAIL: reopen %s errno=%d\n", fdp, errno); return 1; }
    g_rbuf = aligned_alloc(4096, SEQ_BYTES);
    w0 = now_us();
    got = 0;
    while (got < (int)SEQ_BYTES) {
        ssize_t r = read(fd, g_rbuf + got, 128u * 1024u);
        if (r <= 0) break;
        got += (int)r;
    }
    w1 = now_us();
    close(fd);
    printf("[EXT4BENCH] fd read 128K: %.3f MB/s\n", mbps((uint32_t)got, w1 - w0));
    dev_report("fd read");
    {
        int v3 = (got == wr && wr == (int)SEQ_BYTES) && memcmp(g_rbuf, g_payload, SEQ_BYTES) == 0;
        printf("[EXT4BENCH] fd verify=%s\n", v3 ? "OK" : "MISMATCH");
        fflush(stdout);
        verify = verify && v3;
    }
    free(g_rbuf); g_rbuf = NULL;

    /* 512 x 512 B files: create + write + close, then the same with fsync each */
    small = malloc(SMALL_BYTES);
    for (i = 0; i < SMALL_BYTES; i++) small[i] = (uint8_t)(i + 1);
    mark();
    w0 = now_us();
    made = 0;
    for (i = 0; i < SMALL_N; i++) {
        name_n(nm, "f", i);
        join(path, sizeof(path), g_dir, nm);
        fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
        if (fd < 0) break;
        if (write(fd, small, SMALL_BYTES) != SMALL_BYTES) { close(fd); break; }
        close(fd);
        made++;
    }
    w1 = now_us();
    printf("[EXT4BENCH] small files: %d created (%d B each) in %llu ms, %llu files/s\n",
           made, SMALL_BYTES, (unsigned long long)((w1 - w0) / 1000),
           (unsigned long long)((uint64_t)made * 1000000ull / (w1 - w0)));
    dev_report("small create");
    if (made != SMALL_N) { printf("[EXT4BENCH] FAIL: only %d of %d small files\n", made, SMALL_N); verify = 0; }

    if (mkdir(sub, 0755) != 0 && errno != EEXIST) { printf("[EXT4BENCH] FAIL: mkdir %s\n", sub); verify = 0; }
    mark();
    w0 = now_us();
    made = 0;
    for (i = 0; i < SMALL_N; i++) {
        name_n(nm, "g", i);
        join(path, sizeof(path), sub, nm);
        fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
        if (fd < 0) break;
        if (write(fd, small, SMALL_BYTES) != SMALL_BYTES) { close(fd); break; }
        if (fsync(fd) != 0) { close(fd); break; }
        close(fd);
        made++;
    }
    w1 = now_us();
    printf("[EXT4BENCH] small files fsync: %d created (%d B each) in %llu ms, %llu files/s\n",
           made, SMALL_BYTES, (unsigned long long)((w1 - w0) / 1000),
           (unsigned long long)((uint64_t)made * 1000000ull / (w1 - w0)));
    dev_report("small create fsync");
    if (made != SMALL_N) { printf("[EXT4BENCH] FAIL: only %d of %d fsync files\n", made, SMALL_N); verify = 0; }
    for (i = 0; i < SMALL_N; i++) {
        name_n(nm, "g", i);
        join(path, sizeof(path), sub, nm);
        unlink(path);
    }
    rmdir(sub);

    /* small-file random read IOPS (path lookup + read each time) */
    rng = 0x12345678u;
    bad = 0;
    mark();
    q0 = now_us();
    for (i = 0; i < RAND_N; i++) {
        int n2;
        rng = rng * 1103515245u + 12345u;
        name_n(nm, "f", (int)((rng >> 8) % (uint32_t)SMALL_N));
        join(path, sizeof(path), g_dir, nm);
        fd = open(path, O_RDONLY);
        if (fd < 0) { bad++; continue; }
        n2 = (int)read(fd, rb, SMALL_BYTES);
        close(fd);
        if (n2 != SMALL_BYTES || rb[0] != 1 || rb[SMALL_BYTES - 1] != (uint8_t)SMALL_BYTES) bad++;
    }
    q1 = now_us();
    printf("[EXT4BENCH] small random read: %llu IOPS (%d x %d B, bad=%d)\n",
           (unsigned long long)((uint64_t)RAND_N * 1000000ull / (q1 - q0)), RAND_N, SMALL_BYTES, bad);
    dev_report("small read");
    if (bad) verify = 0;

    /* directory listing + stat of every entry, the way `ls -l` would.
     * "." and ".." are counted on purpose: Ext4::ListDir counts them too (its
     * 516 is 514 files + the two dot entries). */
    mark();
    q0 = now_us();
    ne = 0;
    dp = opendir(g_dir);
    if (dp) {
        while ((de = readdir(dp)) != NULL) {
            if (ne < 700) {
                size_t l = strlen(de->d_name);
                if (l > sizeof(list[0]) - 1) l = sizeof(list[0]) - 1;
                memcpy(list[ne], de->d_name, l);
                list[ne][l] = 0;
            }
            ne++;
        }
        closedir(dp);
    }
    q1 = now_us();
    seen = 0;
    t0 = now_us();
    for (i = 0; i < ne && i < 700; i++) {
        struct stat st;
        join(path, sizeof(path), g_dir, list[i]);
        if (stat(path, &st) == 0) seen++;
    }
    t1 = now_us();
    printf("[EXT4BENCH] dir listing: %d entries in %llu us, stat %d in %llu us\n",
           ne, (unsigned long long)(q1 - q0), seen, (unsigned long long)(t1 - t0));
    dev_report("list+stat");

    /* 1000 x 4 KB appends through an fd, then the same with fsync each */
    mark();
    fd = open(app, O_CREAT | O_TRUNC | O_WRONLY | O_APPEND, 0644);
    if (fd >= 0) {
        int k = 0;
        q0 = now_us();
        for (; k < 1000; k++) if (write(fd, g_payload + (uint32_t)k * 4096u, 4096u) != 4096) break;
        q1 = now_us();
        close(fd);
        printf("[EXT4BENCH] append 4K: %d in %llu ms, %llu ops/s\n", k,
               (unsigned long long)((q1 - q0) / 1000),
               (unsigned long long)((uint64_t)k * 1000000ull / (q1 - q0)));
        dev_report("append");
    } else { printf("[EXT4BENCH] append 4K: open FAIL\n"); verify = 0; }

    mark();
    fd = open(app2, O_CREAT | O_TRUNC | O_WRONLY | O_APPEND, 0644);
    if (fd >= 0) {
        int k = 0;
        q0 = now_us();
        for (; k < 1000; k++) {
            if (write(fd, g_payload + (uint32_t)k * 4096u, 4096u) != 4096) break;
            if (fsync(fd) != 0) break;
        }
        q1 = now_us();
        close(fd);
        printf("[EXT4BENCH] append 4K fsync: %d in %llu ms, %llu ops/s\n", k,
               (unsigned long long)((q1 - q0) / 1000),
               (unsigned long long)((uint64_t)k * 1000000ull / (q1 - q0)));
        dev_report("append fsync");
    } else { printf("[EXT4BENCH] append 4K fsync: open FAIL\n"); verify = 0; }

    /* cleanup, timed: unlink is metadata only */
    mark();
    u0 = now_us();
    unlink(seq);
    unlink(fdp);
    unlink(app);
    unlink(app2);
    for (i = 0; i < SMALL_N; i++) {
        name_n(nm, "f", i);
        join(path, sizeof(path), g_dir, nm);
        unlink(path);
    }
    rmdir(g_dir);
    u1 = now_us();
    printf("[EXT4BENCH] unlink: 516 files + rmdir in %llu ms, %llu files/s\n",
           (unsigned long long)((u1 - u0) / 1000),
           (unsigned long long)(516ull * 1000000ull / (u1 - u0)));
    dev_report("unlink");

    printf("[EXT4BENCH] verify %s\n", verify ? "all OK" : "FAILED");
    printf("[EXT4BENCH] end\n");
    fflush(stdout);
    return verify ? 0 : 1;
}
