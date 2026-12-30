// dvtest - data volume (KURONO-DATA mounted) standard test (kurono.dvtest=1)
// runs as uid 0 and uid 1000, on the mounted volume and outside it.
// checks stat/lstat/fstatat/statx/access/open path lengths, concurrent stat of
// two different paths, operations whose first 15 path chars name another entry,
// and protected-path refusals with and without the volume.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef SYS_statx
#define SYS_statx 332
#endif
#ifndef SYS_mknod
#define SYS_mknod 133
#endif
#ifndef SYS_utimensat
#define SYS_utimensat 280
#endif

#define STX_BASIC 0x7FFu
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

static int g_pass, g_fail, g_logs;
static const char* g_mode = "?";

static void ok(int cond, const char* name) {
    if (cond) { g_pass++; return; }
    g_fail++;
    if (g_logs < 240) {
        g_logs++;
        fprintf(stderr, "[dvtest] FAIL %s mode=%s errno=%d\n", name, g_mode, errno);
    }
}

static void okmsg(int cond, const char* name, const char* what, long a, long b) {
    if (cond) { g_pass++; return; }
    g_fail++;
    if (g_logs < 240) {
        g_logs++;
        fprintf(stderr, "[dvtest] FAIL %s %s mode=%s %s=%ld want=%ld errno=%d\n",
                name, what, g_mode, what, a, b, errno);
    }
}

static int mkdirs(const char* path) {
    char b[4200];
    int n = (int)strlen(path);
    if (n <= 0 || n >= (int)sizeof(b)) return -1;
    memcpy(b, path, (size_t)n + 1);
    for (int i = 1; i < n; i++) {
        if (b[i] != '/') continue;
        b[i] = 0;
        if (mkdir(b, 0777) != 0 && errno != EEXIST) { b[i] = '/'; return -1; }
        b[i] = '/';
    }
    if (mkdir(b, 0777) != 0 && errno != EEXIST) return -1;
    if (chmod(b, 0777) != 0) return -1;
    return 0;
}

static int write_all(int fd, const char* b, int n) {
    int off = 0;
    while (off < n) {
        int r = (int)write(fd, b + off, (size_t)(n - off));
        if (r <= 0) return -1;
        off += r;
    }
    return 0;
}

static int make_file(const char* path, const char* data, int len, int mode) {
    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, (mode_t)mode);
    if (fd < 0) return -1;
    if (len > 0 && write_all(fd, data, len) != 0) { close(fd); return -1; }
    close(fd);
    if (chmod(path, (mode_t)mode) != 0) return -1;
    return 0;
}

static int read_file(const char* path, char* buf, int max) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    int n = 0;
    while (n < max) {
        int r = (int)read(fd, buf + n, (size_t)(max - n));
        if (r <= 0) break;
        n += r;
    }
    close(fd);
    return n;
}

static int path_exists(const char* path) {
    struct stat st;
    return stat(path, &st) == 0;
}

static int is_dir_path(const char* path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

// total path length L, under the 8-char base.
static int make_len_path(const char* base, int L, char tag, char* out) {
    int bl = (int)strlen(base);
    if (bl + 2 > L || L > 4000) return -1;
    int p = 0;
    memcpy(out, base, (size_t)bl); p = bl;
    out[p++] = '/';
    out[p++] = tag;
    int comp = 1;
    int left = L - p;
    while (left > 0) {
        if (comp >= 200 && left > 1) {
            out[p++] = '/'; left--; comp = 0;
        } else {
            out[p++] = 'a'; left--; comp++;
        }
    }
    out[p] = 0;
    return (p == L) ? 0 : -1;
}

static const int kLens[] = { 10, 15, 16, 17, 40, 200, 3000 };
static const char kTags[] = "abcdefg";

struct StressArg {
    char path[4096];
    long size;
    unsigned long ino;
    int wfd;
    int fails;
    int first_errno;
    long first_size;
    unsigned long first_ino;
};

static void* stat_stress_thread(void* vp) {
    struct StressArg* a = (struct StressArg*)vp;
    for (int i = 0; i < 20000; i++) {
        struct stat st;
        errno = 0;
        if (stat(a->path, &st) != 0) {
            if (!a->fails) a->first_errno = errno;
            a->fails++;
        } else if ((long)st.st_size != a->size || (unsigned long)st.st_ino != a->ino) {
            if (!a->fails) { a->first_size = (long)st.st_size; a->first_ino = (unsigned long)st.st_ino; }
            a->fails++;
        }
        // another syscall that walks the mount table on this cpu's sibling.
        if (a->wfd >= 0) {
            char c = (char)('a' + (i & 15));
            (void)!write(a->wfd, &c, 1);
        }
    }
    return NULL;
}

static void check_len_file(const char* loc, const char* path, int L, int size, char pattern) {
    char name[96];
    struct stat st;
    errno = 0;
    snprintf(name, sizeof(name), "%s_stat_len_%d", loc, L);
    int sr = stat(path, &st);
    ok(sr == 0, name);
    if (sr == 0) {
        okmsg((long)st.st_size == (long)size, name, "size", (long)st.st_size, (long)size);
        ok(st.st_ino != 0, name);
    }
    errno = 0;
    snprintf(name, sizeof(name), "%s_lstat_len_%d", loc, L);
    struct stat ls;
    int lr = lstat(path, &ls);
    ok(lr == 0, name);
    if (lr == 0 && sr == 0) {
        ok(ls.st_ino == st.st_ino && ls.st_size == st.st_size, name);
        ok(ls.st_mode == st.st_mode, name);
    }
    errno = 0;
    snprintf(name, sizeof(name), "%s_fstatat_len_%d", loc, L);
    struct stat fs;
    int fr = fstatat(AT_FDCWD, path, &fs, 0);
    ok(fr == 0, name);
    if (fr == 0 && sr == 0)
        ok(fs.st_ino == st.st_ino && fs.st_size == st.st_size, name);
    errno = 0;
    snprintf(name, sizeof(name), "%s_fstatat_nf_len_%d", loc, L);
    struct stat nf;
    int nfr = fstatat(AT_FDCWD, path, &nf, AT_SYMLINK_NOFOLLOW);
    ok(nfr == 0, name);
    if (nfr == 0 && sr == 0)
        ok(nf.st_ino == st.st_ino && nf.st_size == st.st_size, name);
    struct kstatx sx;
    memset(&sx, 0, sizeof(sx));
    errno = 0;
    snprintf(name, sizeof(name), "%s_statx_len_%d", loc, L);
    long xr = syscall(SYS_statx, AT_FDCWD, path, 0, STX_BASIC, &sx);
    ok(xr == 0, name);
    if (xr == 0 && sr == 0) {
        okmsg((long)sx.stx_size == (long)st.st_size, name, "size", (long)sx.stx_size, (long)st.st_size);
        okmsg((unsigned long)sx.stx_ino == (unsigned long)st.st_ino, name, "ino", (long)sx.stx_ino, (long)st.st_ino);
        ok((sx.stx_mask & STX_BASIC) == STX_BASIC, name);
    }
    errno = 0;
    snprintf(name, sizeof(name), "%s_access_len_%d", loc, L);
    ok(access(path, F_OK) == 0 && access(path, R_OK) == 0, name);
    int fd = open(path, O_RDONLY);
    errno = 0;
    snprintf(name, sizeof(name), "%s_open_len_%d", loc, L);
    ok(fd >= 0, name);
    if (fd >= 0) {
        struct stat os;
        int ofr = fstat(fd, &os);
        ok(ofr == 0 && (long)os.st_size == (long)size && (sr != 0 || os.st_ino == st.st_ino), name);
        char buf[4096];
        int want = size < (int)sizeof(buf) ? size : (int)sizeof(buf);
        int got = (int)read(fd, buf, (size_t)want);
        int content_ok = (got == want);
        for (int i = 0; content_ok && i < got; i++)
            if (buf[i] != (char)((pattern + i) & 0xff)) content_ok = 0;
        ok(content_ok, name);
        close(fd);
    }
}

static void run_decoy_ops(const char* loc, const char* base, int* idx) {
    char decoy[128], target[160], target2[160], name[128];
    struct stat dst, ddt;
    char buf[64];

    // mkdir
    snprintf(decoy, sizeof(decoy), "%s/t%05d", base, (*idx)++);
    ok(strlen(decoy) == 15, "decoy_mkdir_len");
    unlink(decoy); rmdir(decoy);
    ok(mkdir(decoy, 0755) == 0, "decoy_mkdir_setup");
    snprintf(target, sizeof(target), "%s_m", decoy);
    unlink(target); rmdir(target);
    errno = 0;
    snprintf(name, sizeof(name), "%s_mkdir_decoy", loc);
    int mr = mkdir(target, 0755);
    ok(mr == 0 && is_dir_path(target) && is_dir_path(decoy), name);
    if (mr == 0) rmdir(target);
    ok(is_dir_path(decoy), name);
    rmdir(decoy);

    // rmdir
    snprintf(decoy, sizeof(decoy), "%s/t%05d", base, (*idx)++);
    unlink(decoy); rmdir(decoy);
    ok(mkdir(decoy, 0755) == 0, "decoy_rmdir_setup");
    snprintf(target, sizeof(target), "%s_r", decoy);
    unlink(target); rmdir(target);
    ok(mkdir(target, 0755) == 0, "rmdir_target_setup");
    errno = 0;
    snprintf(name, sizeof(name), "%s_rmdir_decoy", loc);
    int rr = rmdir(target);
    ok(rr == 0 && !path_exists(target) && is_dir_path(decoy), name);
    if (is_dir_path(target)) rmdir(target);
    rmdir(decoy);

    // unlink
    snprintf(decoy, sizeof(decoy), "%s/t%05d", base, (*idx)++);
    unlink(decoy); rmdir(decoy);
    ok(make_file(decoy, "DECOY", 5, 0644) == 0, "decoy_unlink_setup");
    snprintf(target, sizeof(target), "%s_u", decoy);
    unlink(target);
    ok(make_file(target, "TARGET", 6, 0644) == 0, "unlink_target_setup");
    errno = 0;
    snprintf(name, sizeof(name), "%s_unlink_decoy", loc);
    int ur = unlink(target);
    int decoy_ok = read_file(decoy, buf, (int)sizeof(buf)) == 5 && memcmp(buf, "DECOY", 5) == 0;
    ok(ur == 0 && !path_exists(target) && decoy_ok, name);
    unlink(decoy);

    // rename
    snprintf(decoy, sizeof(decoy), "%s/t%05d", base, (*idx)++);
    unlink(decoy); rmdir(decoy);
    ok(make_file(decoy, "DECOY", 5, 0644) == 0, "decoy_rename_setup");
    snprintf(target, sizeof(target), "%s_o", decoy);
    snprintf(target2, sizeof(target2), "%s_n", decoy);
    unlink(target); unlink(target2);
    ok(make_file(target, "OLD", 3, 0644) == 0, "rename_target_setup");
    errno = 0;
    snprintf(name, sizeof(name), "%s_rename_decoy", loc);
    int rnr = rename(target, target2);
    decoy_ok = read_file(decoy, buf, (int)sizeof(buf)) == 5 && memcmp(buf, "DECOY", 5) == 0;
    int new_ok = read_file(target2, buf, (int)sizeof(buf)) == 3 && memcmp(buf, "OLD", 3) == 0;
    ok(rnr == 0 && !path_exists(target) && new_ok && decoy_ok, name);
    unlink(target2); unlink(decoy);

    // link
    snprintf(decoy, sizeof(decoy), "%s/t%05d", base, (*idx)++);
    unlink(decoy); rmdir(decoy);
    ok(make_file(decoy, "DECOY", 5, 0644) == 0, "decoy_link_setup");
    snprintf(target, sizeof(target), "%s_s", decoy);
    snprintf(target2, sizeof(target2), "%s_l", decoy);
    unlink(target); unlink(target2);
    ok(make_file(target, "SRC", 3, 0644) == 0, "link_target_setup");
    errno = 0;
    snprintf(name, sizeof(name), "%s_link_decoy", loc);
    int lkr = link(target, target2);
    int same = stat(target, &dst) == 0 && stat(target2, &ddt) == 0 && dst.st_ino == ddt.st_ino;
    decoy_ok = read_file(decoy, buf, (int)sizeof(buf)) == 5 && memcmp(buf, "DECOY", 5) == 0;
    ok(lkr == 0 && same && decoy_ok, name);
    unlink(target); unlink(target2); unlink(decoy);

    // symlink
    snprintf(decoy, sizeof(decoy), "%s/t%05d", base, (*idx)++);
    unlink(decoy); rmdir(decoy);
    ok(make_file(decoy, "DECOY", 5, 0644) == 0, "decoy_symlink_setup");
    snprintf(target, sizeof(target), "%s_y", decoy);
    unlink(target);
    errno = 0;
    snprintf(name, sizeof(name), "%s_symlink_decoy", loc);
    int syr = symlink("decoy_link_target", target);
    char lb[64]; memset(lb, 0, sizeof(lb));
    ssize_t ln = readlink(target, lb, sizeof(lb) - 1);
    decoy_ok = read_file(decoy, buf, (int)sizeof(buf)) == 5 && memcmp(buf, "DECOY", 5) == 0;
    ok(syr == 0 && ln == 17 && memcmp(lb, "decoy_link_target", 17) == 0 && decoy_ok, name);
    unlink(target); unlink(decoy);

    // chmod
    snprintf(decoy, sizeof(decoy), "%s/t%05d", base, (*idx)++);
    unlink(decoy); rmdir(decoy);
    ok(make_file(decoy, "DECOY", 5, 0644) == 0, "decoy_chmod_setup");
    snprintf(target, sizeof(target), "%s_h", decoy);
    unlink(target);
    ok(make_file(target, "CHM", 3, 0644) == 0, "chmod_target_setup");
    errno = 0;
    snprintf(name, sizeof(name), "%s_chmod_decoy", loc);
    int chr = chmod(target, 0600);
    int m_dec = stat(decoy, &dst) == 0 && (dst.st_mode & 0777) == 0644;
    int m_tgt = stat(target, &ddt) == 0 && (ddt.st_mode & 0777) == 0600;
    ok(chr == 0 && m_dec && m_tgt, name);
    unlink(target); unlink(decoy);

    // utimensat
    snprintf(decoy, sizeof(decoy), "%s/t%05d", base, (*idx)++);
    unlink(decoy); rmdir(decoy);
    ok(make_file(decoy, "DECOY", 5, 0644) == 0, "decoy_ut_setup");
    struct timespec dts[2] = { { 1000000000, 0 }, { 1000000000, 0 } };
    if (utimensat(AT_FDCWD, decoy, dts, 0) != 0) { /* recorded below by stat */ }
    snprintf(target, sizeof(target), "%s_t", decoy);
    unlink(target);
    ok(make_file(target, "UTM", 3, 0644) == 0, "ut_target_setup");
    struct timespec uts[2] = { { 1500000000, 0 }, { 1500000100, 0 } };
    errno = 0;
    snprintf(name, sizeof(name), "%s_utimensat_decoy", loc);
    long utr = syscall(SYS_utimensat, AT_FDCWD, target, uts, 0);
    int t_ok = stat(target, &ddt) == 0 && (long)ddt.st_mtim.tv_sec == 1500000100 && (long)ddt.st_atim.tv_sec == 1500000000;
    int d_ok = stat(decoy, &dst) == 0 && (long)dst.st_mtim.tv_sec == 1000000000;
    ok(utr == 0 && t_ok && d_ok, name);
    int ufd = open(target, O_RDONLY);
    struct timespec uts2[2] = { { 1600000000, 0 }, { 1600000200, 0 } };
    errno = 0;
    snprintf(name, sizeof(name), "%s_futimens_decoy", loc);
    long futr = ufd >= 0 ? syscall(SYS_utimensat, ufd, NULL, uts2, 0) : -1;
    int f_ok = stat(target, &ddt) == 0 && (long)ddt.st_mtim.tv_sec == 1600000200;
    int fd_ok = stat(decoy, &dst) == 0 && (long)dst.st_mtim.tv_sec == 1000000000;
    ok(futr == 0 && f_ok && fd_ok, name);
    if (ufd >= 0) close(ufd);
    unlink(target); unlink(decoy);

    // truncate + ftruncate on an O_RDONLY fd
    snprintf(decoy, sizeof(decoy), "%s/t%05d", base, (*idx)++);
    unlink(decoy); rmdir(decoy);
    ok(make_file(decoy, "0123456789abcdef", 16, 0644) == 0, "decoy_trunc_setup");
    snprintf(target, sizeof(target), "%s_x", decoy);
    unlink(target);
    ok(make_file(target, "0123456789abcdef", 16, 0644) == 0, "trunc_target_setup");
    errno = 0;
    snprintf(name, sizeof(name), "%s_truncate_decoy", loc);
    int trr = truncate(target, 5);
    int td_ok = stat(decoy, &dst) == 0 && dst.st_size == 16 && read_file(decoy, buf, 16) == 16 &&
                memcmp(buf, "0123456789abcdef", 16) == 0;
    int tt_ok = stat(target, &ddt) == 0 && ddt.st_size == 5;
    ok(trr == 0 && td_ok && tt_ok, name);
    int rfd = open(target, O_RDONLY);
    errno = 0;
    snprintf(name, sizeof(name), "%s_ftruncate_rdonly", loc);
    int ftr = rfd >= 0 ? ftruncate(rfd, 0) : -1;
    int after = stat(target, &ddt) == 0 && ddt.st_size == 5;
    ok(ftr == -1 && after, name);
    if (rfd >= 0) close(rfd);
    unlink(target); unlink(decoy);
}

static void run_location(const char* loc, const char* base) {
    mkdirs(base);
    // a symlink on a mounted volume pointing outside it must still exec.
    {
        char lp[256], name[96];
        snprintf(lp, sizeof(lp), "%s/execlink", base);
        unlink(lp);
        int sr = symlink("/system/bin/dvtest", lp);
        pid_t c = sr == 0 ? fork() : -1;
        int st = -1;
        if (c == 0) {
            char* av[] = { (char*)"dvtest", (char*)"noop", lp, NULL };
            char* ev[] = { NULL };
            execve(lp, av, ev);
            _exit(99);
        }
        if (c > 0) waitpid(c, &st, 0);
        snprintf(name, sizeof(name), "%s_exec_symlink_out", loc);
        ok(sr == 0 && c > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0, name);
        unlink(lp);
    }
    for (int i = 0; i < (int)(sizeof(kLens) / sizeof(kLens[0])); i++) {
        int L = kLens[i];
        char path[4096], name[96];
        if (make_len_path(base, L, kTags[i], path) != 0) {
            snprintf(name, sizeof(name), "%s_make_len_%d", loc, L);
            ok(0, name);
            continue;
        }
        char* slash = strrchr(path, '/');
        if (slash && slash != path) {
            *slash = 0;
            int dr = mkdirs(path);
            *slash = '/';
            snprintf(name, sizeof(name), "%s_parents_len_%d", loc, L);
            ok(dr == 0, name);
        }
        int size = 500 + L;
        char buf[512];
        int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
        snprintf(name, sizeof(name), "%s_create_len_%d", loc, L);
        ok(fd >= 0, name);
        if (fd >= 0) {
            int wok = 1;
            int done = 0;
            while (done < size) {
                int n = size - done < (int)sizeof(buf) ? size - done : (int)sizeof(buf);
                for (int k = 0; k < n; k++) buf[k] = (char)((kTags[i] + done + k) & 0xff);
                if (write_all(fd, buf, n) != 0) { wok = 0; break; }
                done += n;
            }
            close(fd);
            ok(wok, name);
        }
        check_len_file(loc, path, L, size, kTags[i]);
        if (L == 3000) {
            // futimens through an fd: the fd path must not be cut short.
            struct stat st;
            if (stat(path, &st) == 0) {
                int ufd = open(path, O_RDONLY);
                struct timespec ts[2] = { { 1400000000, 0 }, { 1400000200, 0 } };
                errno = 0;
                long fr = ufd >= 0 ? syscall(SYS_utimensat, ufd, NULL, ts, 0) : -1;
                struct stat st2;
                int got = stat(path, &st2) == 0 && (long)st2.st_mtim.tv_sec == 1400000200;
                snprintf(name, sizeof(name), "%s_futimens_long", loc);
                ok(fr == 0 && got, name);
                if (ufd >= 0) close(ufd);
            }
        }
    }

    // two threads, two different paths, 20000 stat calls each.
    char p200[4096], p3000[4096];
    make_len_path(base, 200, 'f', p200);
    make_len_path(base, 3000, 'g', p3000);
    struct StressArg a, b;
    memset(&a, 0, sizeof(a)); memset(&b, 0, sizeof(b));
    char dotpath[4100];
    snprintf(dotpath, sizeof(dotpath), "%s/./%s", base, p200 + strlen(base) + 1);
    strcpy(a.path, dotpath);
    snprintf(dotpath, sizeof(dotpath), "%s/./%s", base, p3000 + strlen(base) + 1);
    strcpy(b.path, dotpath);
    char sw1[256], sw2[256];
    snprintf(sw1, sizeof(sw1), "%s/sw1", base);
    snprintf(sw2, sizeof(sw2), "%s/sw2", base);
    a.wfd = open(sw1, O_CREAT | O_WRONLY | O_TRUNC | O_APPEND, 0644);
    b.wfd = open(sw2, O_CREAT | O_WRONLY | O_TRUNC | O_APPEND, 0644);
    struct stat st;
    int s1 = stat(a.path, &st) == 0;
    if (s1) { a.size = (long)st.st_size; a.ino = (unsigned long)st.st_ino; }
    int s2 = stat(b.path, &st) == 0;
    if (s2) { b.size = (long)st.st_size; b.ino = (unsigned long)st.st_ino; }
    char name[96];
    snprintf(name, sizeof(name), "%s_stress_setup", loc);
    ok(s1 && s2 && a.size != b.size && a.ino != b.ino && a.wfd >= 0 && b.wfd >= 0, name);
    if (s1 && s2 && a.wfd >= 0 && b.wfd >= 0) {
        pthread_t th1, th2;
        int c1 = pthread_create(&th1, NULL, stat_stress_thread, &a) == 0;
        int c2 = pthread_create(&th2, NULL, stat_stress_thread, &b) == 0;
        snprintf(name, sizeof(name), "%s_stress_threads", loc);
        ok(c1 && c2, name);
        if (c1) pthread_join(th1, NULL);
        if (c2) pthread_join(th2, NULL);
        snprintf(name, sizeof(name), "%s_stat_thread_200", loc);
        ok(a.fails == 0, name);
        snprintf(name, sizeof(name), "%s_stat_thread_3000", loc);
        ok(b.fails == 0, name);
        if (a.fails || b.fails)
            fprintf(stderr, "[dvtest] stress %s a_fails=%d b_fails=%d a_size=%ld/%ld b_size=%ld/%ld\n",
                    loc, a.fails, b.fails, a.first_size, a.size, b.first_size, b.size);
    }
    if (a.wfd >= 0) close(a.wfd);
    if (b.wfd >= 0) close(b.wfd);

    int idx = 0;
    run_decoy_ops(loc, base, &idx);
}

static const char* const kProtFiles[] = {
    "prot_file", "rename_src", "link_src", "chmod", "ut", "trunc", "unlink"
};

static int prot_path(char* out, int n, const char* root, const char* leaf) {
    return snprintf(out, (size_t)n, "%s/%s", root, leaf) < n ? 0 : -1;
}

static void setup_shared(void) {
    mkdirs("/home/dr");
    mkdirs("/home/du");
    mkdirs("/tmp/dvr");
    mkdirs("/tmp/dvu");
    const char* roots[] = { "/opt", "/system" };
    for (int r = 0; r < 2; r++) {
        char p[256];
        mkdirs(roots[r]);
        prot_path(p, (int)sizeof(p), roots[r], "dvtest_prot_dir");
        mkdir(p, 0755);
        for (int i = 0; i < (int)(sizeof(kProtFiles) / sizeof(kProtFiles[0])); i++) {
            prot_path(p, (int)sizeof(p), roots[r], kProtFiles[i]);
            const char* data = strcmp(kProtFiles[i], "trunc") == 0 ? "0123456789abcdef" :
                               strcmp(kProtFiles[i], "prot_file") == 0 ? "PROTECTED" : "P";
            make_file(p, data, (int)strlen(data), 0644);
        }
    }
}

static void run_protected(void) {
    const char* roots[] = { "/opt", "/system" };
    const char* locs[] = { "vol", "out" };
    char p[256], d[256], n[128];
    struct stat st, st2;

    for (int r = 0; r < 2; r++) {
        const char* root = roots[r];
        const char* loc = locs[r];

        prot_path(p, (int)sizeof(p), root, "dvtest_newdir");
        unlink(p); rmdir(p);
        errno = 0;
        snprintf(n, sizeof(n), "%s_prot_mkdir", loc);
        int ret = mkdir(p, 0755);
        ok(ret == -1 && errno == EPERM && !path_exists(p), n);

        prot_path(p, (int)sizeof(p), root, "dvtest_prot_dir");
        errno = 0;
        snprintf(n, sizeof(n), "%s_prot_rmdir", loc);
        ret = rmdir(p);
        ok(ret == -1 && errno == EPERM && is_dir_path(p), n);

        prot_path(p, (int)sizeof(p), root, "unlink");
        errno = 0;
        snprintf(n, sizeof(n), "%s_prot_unlink", loc);
        ret = unlink(p);
        ok(ret == -1 && errno == EPERM && path_exists(p), n);

        prot_path(p, (int)sizeof(p), root, "rename_src");
        snprintf(d, sizeof(d), "/tmp/dvtest_ren_%s", loc);
        unlink(d);
        errno = 0;
        snprintf(n, sizeof(n), "%s_prot_rename_src", loc);
        ret = rename(p, d);
        ok(ret == -1 && errno == EPERM && path_exists(p) && !path_exists(d), n);

        prot_path(p, (int)sizeof(p), root, "link_src");
        snprintf(d, sizeof(d), "/tmp/dvtest_lnk_%s", loc);
        unlink(d);
        errno = 0;
        snprintf(n, sizeof(n), "%s_prot_link_src", loc);
        ret = link(p, d);
        ok(ret == -1 && errno == EPERM && path_exists(p) && !path_exists(d), n);

        prot_path(p, (int)sizeof(p), root, "dvtest_sym");
        unlink(p);
        snprintf(d, sizeof(d), "/tmp/dvtest_sym_target");
        errno = 0;
        snprintf(n, sizeof(n), "%s_prot_symlink", loc);
        ret = symlink(d, p);
        ok(ret == -1 && errno == EPERM && !path_exists(p), n);

        prot_path(p, (int)sizeof(p), root, "chmod");
        errno = 0;
        snprintf(n, sizeof(n), "%s_prot_chmod", loc);
        ret = chmod(p, 0777);
        ok(ret == -1 && errno == EPERM &&
           stat(p, &st) == 0 && (st.st_mode & 0777) == 0644, n);

        prot_path(p, (int)sizeof(p), root, "ut");
        struct timespec ts[2] = { { 1700000000, 0 }, { 1700000100, 0 } };
        if (stat(p, &st) != 0) st.st_mtim.tv_sec = 0;
        errno = 0;
        snprintf(n, sizeof(n), "%s_prot_utimensat", loc);
        ret = (int)syscall(SYS_utimensat, AT_FDCWD, p, ts, 0);
        ok(ret == -1 && errno == EPERM &&
           stat(p, &st2) == 0 && st2.st_mtim.tv_sec == st.st_mtim.tv_sec, n);
        int fd = open(p, O_RDONLY);
        errno = 0;
        snprintf(n, sizeof(n), "%s_prot_futimens", loc);
        long fr = fd >= 0 ? syscall(SYS_utimensat, fd, NULL, ts, 0) : -1;
        ok(fr == -1 && errno == EPERM &&
           stat(p, &st2) == 0 && st2.st_mtim.tv_sec == st.st_mtim.tv_sec, n);
        if (fd >= 0) close(fd);

        prot_path(p, (int)sizeof(p), root, "trunc");
        errno = 0;
        snprintf(n, sizeof(n), "%s_prot_truncate", loc);
        ret = truncate(p, 0);
        ok(ret == -1 && errno == EPERM &&
           stat(p, &st) == 0 && st.st_size == 16, n);
        int rfd = open(p, O_RDONLY);
        errno = 0;
        snprintf(n, sizeof(n), "%s_prot_ftruncate_rdonly", loc);
        int ftr = rfd >= 0 ? ftruncate(rfd, 0) : -1;
        ok(ftr == -1 &&
           stat(p, &st2) == 0 && st2.st_size == 16, n);
        if (rfd >= 0) close(rfd);

        prot_path(p, (int)sizeof(p), root, "dvtest_mknod");
        unlink(p);
        errno = 0;
        snprintf(n, sizeof(n), "%s_prot_mknod", loc);
        long mnr = syscall(SYS_mknod, p, S_IFREG | 0644, 0);
        ok(mnr == -1 && errno == EPERM && !path_exists(p), n);
    }
}

int main(int argc, char** argv) {
    if (argc > 1 && strcmp(argv[1], "noop") == 0) {
        if (argc < 3) return 0;
        char b[4096];
        ssize_t n = readlink("/proc/self/exe", b, sizeof(b) - 1);
        if (n <= 0) return 3;
        b[n] = 0;
        (void)argv[2];
        return b[0] == '/' ? 0 : 4;
    }
    int is_root = argc > 1 && strcmp(argv[1], "root") == 0;
    g_mode = is_root ? "root" : "user";
    fprintf(stderr, "[dvtest] start mode=%s uid=%u\n", g_mode, (unsigned)getuid());
    if (is_root) {
        setup_shared();
        run_location("vol", "/home/dr");
        run_location("out", "/tmp/dvr");
    } else {
        run_location("vol", "/home/du");
        run_location("out", "/tmp/dvu");
        run_protected();
    }
    fprintf(stderr, "[dvtest] DONE mode=%s pass=%d fail=%d\n", g_mode, g_pass, g_fail);
    return g_fail ? 1 : 0;
}
