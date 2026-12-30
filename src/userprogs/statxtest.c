// statxtest - checks of statx(2) against stat(2) (kurono.statxtest=1, headless).
//
// Every case compares statx with the stat spelling that already works, so a field that
// drifts, an ext4 path that statx skips, or an ungated write shows up here. It also runs
// statx over a tree that a sibling thread creates and removes, which is the race a raw
// node read can fall into.
//
//   [statxtest] PASS cases=<n>
//   [statxtest] FAIL <case> ...          (first failure, then DONE)
//   [statxtest] DONE pass=<n> fail=<n>
//
// usage: statxtest [secs]   (churn duration, default 2 s)
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef SYS_statx
#define SYS_statx 332
#endif
#define STX_BASIC 0x7FFu
#define STX_AT_SYMLINK_NOFOLLOW 0x100u
#define STX_AT_EMPTY_PATH       0x1000u

// the kernel's struct LinuxStatx (Linux 5.x layout), which is also musl's:
// musl exposes struct statx through <sys/stat.h> only with _GNU_SOURCE +
// kernel headers, so declare the exact byte layout here.
struct kstatx_ts { int64_t tv_sec; uint32_t tv_nsec; int32_t __res; };
struct kstatx {
    uint32_t stx_mask;
    uint32_t stx_blksize;
    uint64_t stx_attributes;
    uint32_t stx_nlink;
    uint32_t stx_uid;
    uint32_t stx_gid;
    uint16_t stx_mode;
    uint16_t __spare0[1];
    uint64_t stx_ino;
    uint64_t stx_size;
    uint64_t stx_blocks;
    uint64_t stx_attributes_mask;
    struct kstatx_ts stx_atime;
    struct kstatx_ts stx_btime;
    struct kstatx_ts stx_ctime;
    struct kstatx_ts stx_mtime;
    uint32_t stx_rdev_major, stx_rdev_minor;
    uint32_t stx_dev_major, stx_dev_minor;
    uint64_t stx_mnt_id;
    uint64_t __spare2;
    uint64_t __spare3[12];
};

static int g_pass, g_fail;
static volatile int g_stop;

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)(ts.tv_nsec / 1000000);
}
static void logs(const char* s) { if (s && *s) (void)!write(2, s, strlen(s)); }
static void logdec(long v) { char b[24]; int n = 0; if (v < 0) { logs("-"); v = -v; } do { b[n++] = (char)('0' + v % 10); v /= 10; } while (v); while (n) { char c = b[--n]; (void)!write(2, &c, 1); } }

static void report(const char* name, int ok, const char* detail) {
    if (ok) { g_pass++; return; }
    g_fail++;
    logs("[statxtest] FAIL ");
    logs(name);
    if (detail && *detail) { logs(" : "); logs(detail); }
    logs("\n");
}

static long do_statx(int dirfd, const char* path, int flags, struct kstatx* st) {
    return syscall(SYS_statx, dirfd, path, flags, STX_BASIC, st);
}

// the type bits both spellings must agree on
static uint32_t s_ifmt(uint32_t mode) { return mode & 0170000u; }

// statx(path) must agree with stat(path), success or errno. (this kernel has no
// kvfs node for /dev/null - stat answers ENOENT there too - so a case that only
// asserts "success" would be testing the test, not parity.)
static void cmp_path(const char* name, const char* path, int use_lstat) {
    struct kstatx sx;
    struct stat st;
    errno = 0;
    long r = do_statx(-100, path, 0, &sx);
    int e1 = errno;
    errno = 0;
    int sr = use_lstat ? lstat(path, &st) : stat(path, &st);
    int e2 = errno;
    char d[256];
    if (r != 0 || sr != 0) {
        snprintf(d, sizeof(d), "statx rc=%ld errno=%d | stat rc=%d errno=%d", r, e1, sr, e2);
        report(name, r != 0 && sr != 0 && e1 == e2, d);
        return;
    }
    int ok = s_ifmt(sx.stx_mode) == s_ifmt((uint32_t)st.st_mode) &&
             (sx.stx_mode & 07777) == ((uint32_t)st.st_mode & 07777) &&
             sx.stx_size == (uint64_t)st.st_size &&
             sx.stx_nlink == (uint32_t)st.st_nlink &&
             sx.stx_uid == (uint32_t)st.st_uid &&
             sx.stx_gid == (uint32_t)st.st_gid &&
             (sx.stx_mask & STX_BASIC) == STX_BASIC &&
             sx.stx_blksize != 0;
    snprintf(d, sizeof(d), "sx mode=%o size=%llu nlink=%u mask=%x | st mode=%o size=%lld nlink=%lu",
             sx.stx_mode, (unsigned long long)sx.stx_size, sx.stx_nlink, sx.stx_mask,
             st.st_mode, (long long)st.st_size, (unsigned long)st.st_nlink);
    report(name, ok, d);
}

// a path that must not exist must be ENOENT from both spellings.
static void cmp_missing(const char* name, const char* path) {
    struct kstatx sx;
    struct stat st;
    errno = 0;
    long r = do_statx(-100, path, 0, &sx);
    int e1 = errno;
    errno = 0;
    int sr = stat(path, &st);
    int e2 = errno;
    char d[160];
    snprintf(d, sizeof(d), "statx rc=%ld errno=%d | stat rc=%d errno=%d", r, e1, sr, e2);
    report(name, r != 0 && e1 == ENOENT && sr != 0 && e2 == ENOENT, d);
}

// AT_EMPTY_PATH on an open fd must equal fstat of that fd. This also covers the char-dev
// fd set (a console fd's path lookup would ENOENT, and it must not touch /dev state
// without kls held) and a directory fd (the no-handle kvfs leg).
static void cmp_empty_fd(const char* name, int fd) {
    struct kstatx sx;
    struct stat st;
    long r = do_statx(fd, "", STX_AT_EMPTY_PATH, &sx);
    int e1 = errno;
    int sr = fstat(fd, &st);
    char d[192];
    if (r != 0 || sr != 0) {
        snprintf(d, sizeof(d), "statx rc=%ld errno=%d fstat rc=%d", r, e1, sr);
        report(name, 0, d);
        return;
    }
    int ok = s_ifmt(sx.stx_mode) == s_ifmt((uint32_t)st.st_mode) &&
             (sx.stx_mode & 07777) == ((uint32_t)st.st_mode & 07777) &&
             sx.stx_size == (uint64_t)st.st_size;
    snprintf(d, sizeof(d), "sx mode=%o size=%llu | st mode=%o size=%lld",
             sx.stx_mode, (unsigned long long)sx.stx_size, st.st_mode, (long long)st.st_size);
    report(name, ok, d);
}
static void cmp_empty_path(const char* name, const char* path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) { char d[96]; snprintf(d, sizeof(d), "open errno=%d", errno); report(name, 0, d); return; }
    cmp_empty_fd(name, fd);
    close(fd);
}

// newfstatat(fd, "", buf, AT_EMPTY_PATH) is the same fstat spelling glibc and musl use.
// The x64 entry must not rewrite the empty path to the fd's recorded path, since that
// walks /dev/pts/N and fails. The result must equal fstat of the fd.
#ifndef SYS_newfstatat
#define SYS_newfstatat 262
#endif
static void cmp_empty_fstatat(const char* name, int fd) {
    struct stat st, ref;
    errno = 0;
    long r = syscall(SYS_newfstatat, fd, "", &st, STX_AT_EMPTY_PATH);
    int e1 = errno;
    int sr = fstat(fd, &ref);
    char d[192];
    if (r != 0 || sr != 0) {
        snprintf(d, sizeof(d), "newfstatat rc=%ld errno=%d fstat rc=%d", r, e1, sr);
        report(name, 0, d);
        return;
    }
    int ok = s_ifmt((uint32_t)st.st_mode) == s_ifmt((uint32_t)ref.st_mode) &&
             st.st_size == ref.st_size;
    snprintf(d, sizeof(d), "nst mode=%o size=%lld | st mode=%o size=%lld",
             st.st_mode, (long long)st.st_size, ref.st_mode, (long long)ref.st_size);
    report(name, ok, d);
}

// AT_SYMLINK_NOFOLLOW on a symlink must report the LINK (S_IFLNK), lstat-style.
static void cmp_nofollow(const char* name, const char* linkpath) {
    struct kstatx sx;
    struct stat st;
    long r = do_statx(-100, linkpath, STX_AT_SYMLINK_NOFOLLOW, &sx);
    int sr = lstat(linkpath, &st);
    char d[192];
    if (r != 0 || sr != 0) {
        snprintf(d, sizeof(d), "statx rc=%ld errno=%d lstat rc=%d errno=%d", r, errno, sr, errno);
        report(name, 0, d);
        return;
    }
    int ok = s_ifmt(sx.stx_mode) == 0120000u && s_ifmt((uint32_t)st.st_mode) == 0120000u;
    snprintf(d, sizeof(d), "sx mode=%o st mode=%o", sx.stx_mode, st.st_mode);
    // the link exists by construction; if the kernel followed it, this fails
    report(name, ok, d);
    // and following it must NOT be a symlink (or must be ENOENT for a dangling one)
    struct kstatx fy;
    if (do_statx(-100, linkpath, 0, &fy) == 0)
        report("nofollow-followed-notlink", s_ifmt(fy.stx_mode) != 0120000u, "statx without NOFOLLOW reported a symlink");
}

// an ungated write must never land here. A kernel address must give -EFAULT, not a
// fault. 8 is unmapped in every user process.
static void test_bad_ptr(void) {
    struct kstatx* bad = (struct kstatx*)(uintptr_t)8;
    errno = 0;
    long r = do_statx(-100, "/", 0, bad);
    char d[96];
    snprintf(d, sizeof(d), "rc=%ld errno=%d (want -1/EFAULT)", r, errno);
    report("bad-statxbuf-user", r == -1 && errno == EFAULT, d);
    // and a NULL pointer
    errno = 0;
    r = do_statx(-100, "/", 0, (struct kstatx*)(uintptr_t)0);
    snprintf(d, sizeof(d), "rc=%ld errno=%d (want -1/EFAULT)", r, errno);
    report("bad-statxbuf-null", r == -1 && errno == EFAULT, d);
}

// the use-after-free window: statx the churn directory while a sibling creates
// and removes files in it. every answer must be success or ENOENT, never another
// errno, and a successful answer must be a sane directory or regular file.
static volatile int g_churn_files;
static void* churn_thread(void* arg) {
    (void)arg;
    char p[96];
    unsigned n = 0;
    while (!g_stop) {
        snprintf(p, sizeof(p), "/system/tmp/statxchurn/f%u", n & 15);
        int fd = open(p, O_CREAT | O_WRONLY, 0644);
        if (fd >= 0) { (void)!write(fd, "x", 1); close(fd); }
        unlink(p);
        n++;
        g_churn_files = (int)n;
    }
    return 0;
}
static void test_churn(unsigned secs) {
    mkdir("/system/tmp/statxchurn", 0755);
    pthread_t th;
    if (pthread_create(&th, 0, churn_thread, 0) != 0) { report("churn-thread", 0, "pthread_create"); return; }
    uint64_t until = now_ms() + (uint64_t)secs * 1000ull;
    unsigned long ok = 0, enoent = 0, other = 0;
    while (now_ms() < until) {
        struct kstatx sx;
        long r = do_statx(-100, "/system/tmp/statxchurn", 0, &sx);
        if (r == 0) {
            if (s_ifmt(sx.stx_mode) != 0040000u) other++;
            else ok++;
        } else if (errno == ENOENT) enoent++;
        else other++;
    }
    g_stop = 1;
    pthread_join(th, 0);
    char d[160];
    snprintf(d, sizeof(d), "dir_ok=%lu enoent=%lu other=%lu created=%d", ok, enoent, other, g_churn_files);
    report("churn", ok > 0 && other == 0, d);
}

int main(int argc, char** argv) {
    unsigned secs = 2;
    if (argc > 1) { int v = atoi(argv[1]); if (v > 0) secs = (unsigned)v; }
    signal(SIGPIPE, SIG_IGN);
    logs("[statxtest] start\n");

    // the kvfs legs, on paths the tree always has
    cmp_path("kvfs-file", "/system/etc/hostname", 0);
    cmp_path("kvfs-dir", "/system", 0);
    cmp_path("kvfs-root", "/", 0);
    cmp_path("devnull-parity", "/dev/null", 0);
    cmp_path("kvfs-proc-self", "/proc/self", 0);
    cmp_missing("missing", "/system/no/such/path/statx");

    // fd leg, and the two ungated-pointer cases
    cmp_empty_path("empty-path-file", "/system/etc/hostname");
    cmp_empty_fd("empty-path-console", 1);   // the char-dev set, not a path lookup
    cmp_empty_fstatat("empty-fstatat-console", 1);
    {
        int dfd = open("/system", O_RDONLY | O_DIRECTORY);
        if (dfd >= 0) {
            cmp_empty_fd("empty-path-dir", dfd);
            cmp_empty_fstatat("empty-fstatat-dir", dfd);
            close(dfd);
        } else report("empty-path-dir", 0, "open /system O_DIRECTORY failed");
    }
    test_bad_ptr();

    // ext4 (only meaningful when an ext4 volume is mounted at /). the ext4
    // runner mounts it ~3 s after boot, about when this program starts, so give
    // it up to 6 s to appear; with no ext4 volume at all this just costs 6 s once.
    struct stat e4;
    int have_e4 = 0;
    for (int i = 0; i < 60; i++) {
        if (stat("/e4p0.bin", &e4) == 0) { have_e4 = 1; break; }
        struct timespec ts = { 0, 100 * 1000 * 1000 };
        nanosleep(&ts, 0);
    }
    if (have_e4) {
        cmp_path("ext4-file", "/e4p0.bin", 0);
        cmp_path("ext4-dir", "/e4d", 0);
        cmp_missing("ext4-missing", "/no-such-ext4-path");
    } else {
        logs("[statxtest] no ext4 volume (skipping the ext4 legs)\n");
    }

    // symlink legs (kvfs /system -> /kurono/system is the one the tree carries)
    struct stat ls;
    if (lstat("/kurono/system", &ls) == 0 && S_ISLNK(ls.st_mode))
        cmp_nofollow("nofollow-link", "/kurono/system");
    else
        logs("[statxtest] /kurono/system is not a symlink here (skipping nofollow)\n");

    test_churn(secs);

    logs("[statxtest] DONE pass=");
    logdec(g_pass);
    logs(" fail=");
    logdec(g_fail);
    logs("\n");
    return g_fail ? 1 : 0;
}
