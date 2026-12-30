#define _GNU_SOURCE
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <sched.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/wait.h>
#include <sys/syscall.h>

#define NPAT 4
static const char* const g_pat_path[NPAT] = { "/e4p0.bin", "/e4p1.bin", "/e4p2.bin", "/e4p3.bin" };
static const uint64_t g_pat_size[NPAT]    = { 5000, 70000, 300000, 1500000 };
#define NS 8                      // stable files /e4d/s0..s7: size 64 + 100*k, byte (i*3+k)&255
#define NC 6                      // churn DIRECTORIES /e4d/d0..d5, made by mkdir and removed by rmdir (open(O_CREAT) of a new file creates it in kvfs, never on ext4)
#define SEQ_PATH "/e4seq.bin"
#define SEQ_SIZE 102400u          // 200 blocks of 512, block b is filled with byte b
#define NW 2
static const char* const g_w_path[NW] = { "/e4w0.dat", "/e4w1.dat" };
#define REC 512u
#define W_CAP (256u * REC)        // a writer wraps at 128 KB and overwrites with ver+1

static uint64_t g_deadline_ms;

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)(ts.tv_nsec / 1000000);
}
static void logs(const char* s) { if (s && *s) (void)!write(2, s, strlen(s)); }
static void logu(uint64_t v) {
    char t[24]; int k = 0;
    if (v == 0) t[k++] = '0';
    while (v) { t[k++] = (char)('0' + (int)(v % 10)); v /= 10; }
    char b[24]; int n = 0;
    while (k) b[n++] = t[--k];
    (void)!write(2, b, (size_t)n);
}
static inline void st_add(volatile uint64_t* p, uint64_t v) { __atomic_add_fetch(p, v, __ATOMIC_RELAXED); }

static volatile uint64_t c_pread, c_pread_b, c_seqchunk, c_fstat, c_lseek, c_open, c_stat;
static volatile uint64_t c_mstat, c_macc, c_mopen, c_mdir, c_mnames, c_mcreate, c_munlink, c_menoent;
static volatile uint64_t c_wrec, c_wrap, c_wread, c_wrec_ok, c_wzero, c_rounds, c_fail;
static volatile int g_failed;
static char g_reason[128];

// first failure wins; the reason is kept for the verdict line.
static void fail(const char* what, uint64_t a, uint64_t b) {
    st_add(&c_fail, 1);
    if (__atomic_exchange_n(&g_failed, 1, __ATOMIC_ACQ_REL)) return;
    char* p = g_reason;
    const char* e = g_reason + sizeof(g_reason) - 24;
    while (*what && p < e) *p++ = *what++;
    *p++ = ' ';
    char t[24]; int k = 0; uint64_t v = a;
    if (!v) t[k++] = '0';
    while (v && k < 20) { t[k++] = (char)('0' + (int)(v % 10)); v /= 10; }
    while (k) *p++ = t[--k];
    *p++ = ' ';
    v = b; if (!v) t[k++] = '0';
    while (v && k < 20) { t[k++] = (char)('0' + (int)(v % 10)); v /= 10; }
    while (k) *p++ = t[--k];
    *p = 0;
    logs("[ext4t] FAIL "); logs(g_reason); logs("\n");
}
static int stop(void) { return g_failed || now_ms() >= g_deadline_ms; }

static uint32_t rng_next(uint32_t* s) {
    uint32_t x = *s ? *s : 0x9E3779B9u;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    *s = x; return x;
}

// pattern byte of file id at offset i; the image builder uses the same formula.
static inline uint8_t pat_at(unsigned id, uint64_t i) {
    return (uint8_t)(i * 7u + (i >> 10) * 13u + (uint64_t)id * 29u + 3u);
}
static int pat_check(unsigned id, uint64_t off, const uint8_t* b, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (b[i] != pat_at(id, off + i)) return (int)(i + 1);
    return 0;
}

// self-checking 512-byte record
static void rec_fill(uint8_t* b, uint32_t idx, uint32_t ver) {
    uint32_t* w = (uint32_t*)b;
    w[0] = 0xE4E40000u ^ idx; w[1] = idx; w[2] = ver; w[3] = 0;
    for (uint32_t i = 16; i < REC; i++) b[i] = (uint8_t)(idx * 3u + ver * 5u + i);
}
// 0 = valid record, 1 = all zero (not written yet), -1 = torn/garbage
static int rec_check(const uint8_t* b, uint32_t idx) {
    const uint32_t* w = (const uint32_t*)b;
    int zero = 1;
    for (uint32_t i = 0; i < REC; i++) if (b[i]) { zero = 0; break; }
    if (zero) return 1;
    if (w[0] != (0xE4E40000u ^ idx) || w[1] != idx || w[3] != 0) return -1;
    uint32_t ver = w[2];
    for (uint32_t i = 16; i < REC; i++)
        if (b[i] != (uint8_t)(idx * 3u + ver * 5u + i)) return -1;
    return 0;
}

// shared fds for the positional readers
static int g_shared_fd[NPAT];

static void pread_round(int fd, unsigned id, uint8_t* buf, uint32_t* seed) {
    uint64_t sz = g_pat_size[id];
    uint64_t off = rng_next(seed) % (sz + 64);          // sometimes at or past EOF
    uint32_t len = 1 + rng_next(seed) % 40000;
    uint64_t want = off >= sz ? 0 : (off + len > sz ? sz - off : len);
    ssize_t r = pread(fd, buf, len, (off_t)off);
    st_add(&c_pread, 1);
    if (r < 0) { fail("pread errno", (uint64_t)errno, id); return; }
    if ((uint64_t)r != want) { fail("pread len", (uint64_t)r, want); return; }
    st_add(&c_pread_b, (uint64_t)r);
    int bad = pat_check(id, off, buf, (size_t)r);
    if (bad) fail("pread data", id, off + (uint64_t)bad - 1);
}

static void* th_pread(void* arg) {
    uint32_t seed = 0x1234567u + (uint32_t)(uintptr_t)arg * 977u;
    uint8_t* buf = (uint8_t*)malloc(41000);
    if (!buf) { fail("malloc", 0, 0); return 0; }
    while (!stop()) {
        unsigned id = rng_next(&seed) % NPAT;
        pread_round(g_shared_fd[id], id, buf, &seed);
    }
    free(buf);
    return 0;
}

// private fd: lseek + read + fstat answers.
static void fd_round(unsigned id, uint8_t* buf, uint32_t* seed) {
    int fd = open(g_pat_path[id], O_RDONLY);
    if (fd < 0) { fail("open", (uint64_t)errno, id); return; }
    st_add(&c_open, 1);
    uint64_t sz = g_pat_size[id];
    struct stat st;
    if (fstat(fd, &st) != 0 || (uint64_t)st.st_size != sz) {
        fail("fstat size", (uint64_t)st.st_size, sz); close(fd); return;
    }
    st_add(&c_fstat, 1);
    // Ext4::Seek returns 0 on success, not the new offset (a driver quirk the host harness pins),
    // so the return value is not checked: the read that follows proves where the offset landed.
    (void)lseek(fd, 0, SEEK_END);
    uint64_t off = rng_next(seed) % sz;
    (void)lseek(fd, (off_t)off, SEEK_SET);
    st_add(&c_lseek, 2);
    uint32_t len = 1 + rng_next(seed) % 20000;
    uint64_t want = off + len > sz ? sz - off : len;
    ssize_t r = read(fd, buf, len);
    if ((uint64_t)r != want) { fail("read len", (uint64_t)r, want); close(fd); return; }
    int bad = pat_check(id, off, buf, (size_t)r);
    if (bad) { fail("read data", id, off + (uint64_t)bad - 1); close(fd); return; }
    // the offset must now sit right after the bytes returned: the next read continues there
    uint64_t at = off + (uint64_t)r;
    uint32_t len2 = 1 + rng_next(seed) % 5000;
    uint64_t want2 = at >= sz ? 0 : (at + len2 > sz ? sz - at : len2);
    ssize_t r2 = read(fd, buf, len2);
    if ((uint64_t)r2 != want2) { fail("read2 len", (uint64_t)r2, want2); close(fd); return; }
    bad = pat_check(id, at, buf, (size_t)r2);
    if (bad) fail("read2 data", id, at + (uint64_t)bad - 1);
    close(fd);
}

static void* th_fd(void* arg) {
    uint32_t seed = 0xABCDEF1u + (uint32_t)(uintptr_t)arg * 131u;
    uint8_t* buf = (uint8_t*)malloc(21000);
    if (!buf) { fail("malloc", 0, 1); return 0; }
    while (!stop()) fd_round(rng_next(&seed) % NPAT, buf, &seed);
    free(buf);
    return 0;
}

// open/close churn: small pread + stat() by path.
static void* th_churn(void* arg) {
    uint32_t seed = 0x5151u + (uint32_t)(uintptr_t)arg * 71u;
    uint8_t b[64];
    while (!stop()) {
        unsigned id = rng_next(&seed) % NPAT;
        int fd = open(g_pat_path[id], O_RDONLY);
        if (fd < 0) { fail("churn open", (uint64_t)errno, id); break; }
        st_add(&c_open, 1);
        uint64_t off = rng_next(&seed) % (g_pat_size[id] - 64);
        ssize_t r = pread(fd, b, sizeof(b), (off_t)off);
        if (r != (ssize_t)sizeof(b)) fail("churn pread", (uint64_t)r, id);
        else if (pat_check(id, off, b, sizeof(b))) fail("churn data", id, off);
        st_add(&c_pread, 1);
        close(fd);
        struct stat st;
        if (stat(g_pat_path[id], &st) != 0 || (uint64_t)st.st_size != g_pat_size[id])
            fail("churn stat", (uint64_t)st.st_size, g_pat_size[id]);
        st_add(&c_stat, 1);
    }
    return 0;
}

// namespace readers that race a creator and an unlinker.
static void spath(char* d, unsigned k) { memcpy(d, "/e4d/s", 6); d[6] = (char)('0' + k); d[7] = 0; }
static void dpath(char* d, unsigned k) { memcpy(d, "/e4d/d", 6); d[6] = (char)('0' + k); d[7] = 0; }
static uint64_t s_size(unsigned k) { return 64u + 100u * k; }

static void meta_stable(unsigned k, uint8_t* buf) {
    char p[16]; spath(p, k);
    struct stat st;
    if (stat(p, &st) != 0) { fail("meta stat stable", (uint64_t)errno, k); return; }
    if (!S_ISREG(st.st_mode) || (uint64_t)st.st_size != s_size(k) || st.st_nlink != 1)
        fail("meta stat stable shape", (uint64_t)st.st_size, k);
    struct stat l;
    if (lstat(p, &l) != 0 || (uint64_t)l.st_size != s_size(k)) fail("meta lstat stable", (uint64_t)errno, k);
    struct stat f;
    if (fstatat(AT_FDCWD, p, &f, 0) != 0 || (uint64_t)f.st_size != s_size(k)) fail("meta fstatat stable", (uint64_t)errno, k);
    st_add(&c_mstat, 3);
    if (access(p, F_OK) != 0) fail("meta access stable", (uint64_t)errno, k);
    char np[24]; memcpy(np, p, 7); np[7] = 'x'; np[8] = 0;
    if (access(np, F_OK) == 0 || errno != ENOENT) fail("meta access absent", (uint64_t)errno, k);
    st_add(&c_macc, 2);
    int fd = open(p, O_RDONLY);
    if (fd < 0) { fail("meta open stable", (uint64_t)errno, k); return; }
    struct stat fs;
    if (fstat(fd, &fs) != 0 || (uint64_t)fs.st_size != s_size(k)) fail("meta fstat stable", (uint64_t)fs.st_size, k);
    uint64_t n = s_size(k);
    ssize_t r = pread(fd, buf, n, 0);
    if (r != (ssize_t)n) fail("meta pread stable", (uint64_t)r, k);
    else for (uint64_t i = 0; i < n; i++)
        if (buf[i] != (uint8_t)((i * 3 + k) & 255)) { fail("meta data stable", k, i); break; }
    close(fd);
    st_add(&c_mopen, 1);
}

static void meta_churn_file(unsigned k, uint8_t* buf) {
    (void)buf;
    char p[16]; dpath(p, k);
    struct stat st;
    if (stat(p, &st) == 0) {
        if (!S_ISDIR(st.st_mode)) fail("meta churn stat shape", (uint64_t)st.st_mode, k);
    } else if (errno != ENOENT) fail("meta churn stat errno", (uint64_t)errno, k);
    else st_add(&c_menoent, 1);
    st_add(&c_mstat, 1);
    int fd = open(p, O_RDONLY);
    if (fd >= 0) {
        struct stat fs;
        if (fstat(fd, &fs) != 0 || !S_ISDIR(fs.st_mode)) fail("meta churn fstat", (uint64_t)fs.st_mode, k);
        close(fd);
    } else if (errno != ENOENT) fail("meta churn open errno", (uint64_t)errno, k);
    else st_add(&c_menoent, 1);
    st_add(&c_mopen, 1);
}

static void* th_meta(void* arg) {
    uint32_t seed = 0xABCDu + (uint32_t)(uintptr_t)arg * 977u;
    uint8_t* buf = (uint8_t*)malloc(4096);
    if (!buf) { fail("meta malloc", 0, 0); return 0; }
    struct stat st;
    while (!stop()) {
        unsigned r = rng_next(&seed);
        if ((r & 3) == 0) meta_churn_file((r >> 4) % NC, buf);
        else meta_stable((r >> 4) % NS, buf);
        if ((r & 15) == 1) {
            if (stat("/e4d", &st) != 0 || !S_ISDIR(st.st_mode)) fail("meta stat dir", (uint64_t)errno, 0);
            st_add(&c_mstat, 1);
        }
    }
    free(buf);
    return 0;
}

struct e4_dirent64 { uint64_t d_ino; int64_t d_off; uint16_t d_reclen; uint8_t d_type; char d_name[]; };

// one full listing of /e4d: every name must be known, every stable name must be there.
static void list_round(uint8_t* buf, size_t cap) {
    int fd = open("/e4d", O_RDONLY | O_DIRECTORY);
    if (fd < 0) { fail("dir open", (uint64_t)errno, 0); return; }
    unsigned seen = 0;
    long ncalls_n[8] = {0}; int ncalls = 0;   // kept for the failure report
    for (int calls = 0; calls < 8; calls++) {
        long n = syscall(SYS_getdents64, fd, buf, cap);
        ncalls_n[calls] = n; ncalls = calls + 1;
        if (n < 0) { fail("getdents64", (uint64_t)errno, 0); break; }
        if (n == 0) break;
        long o = 0;
        while (o < n) {
            struct e4_dirent64* de = (struct e4_dirent64*)(buf + o);
            if (de->d_reclen < 20 || o + de->d_reclen > n || (de->d_reclen & 7)) { fail("dirent reclen", de->d_reclen, (uint64_t)o); close(fd); return; }
            const char* nm = de->d_name;
            size_t nl = strnlen(nm, (size_t)(n - o - 19));
            int ok = 0;
            if (nl == 1 && nm[0] == '.') ok = 1;
            else if (nl == 2 && nm[0] == '.' && nm[1] == '.') ok = 1;
            else if (nl == 2 && nm[0] == 's' && nm[1] >= '0' && nm[1] < '0' + NS) { ok = 1; seen |= 1u << (nm[1] - '0'); }
            else if (nl == 2 && nm[0] == 'd' && nm[1] >= '0' && nm[1] < '0' + NC) ok = 1;
            else if (nl == 3 && nm[0] == 'n' && nm[1] == 's' && (nm[2] == 'A' || nm[2] == 'B')) ok = 1;   // nsA and nsB are the namespace test directories.
            else if (nl == 2 && nm[0] == 'w' && nm[1] == 'r') ok = 1;   // the write test directory.
            if (!ok) { fail("dirent garbage name", nl, de->d_ino); close(fd); return; }
            if (de->d_ino == 0) { fail("dirent ino 0", 0, 0); close(fd); return; }
            st_add(&c_mnames, 1);
            o += de->d_reclen;
        }
    }
    close(fd);
    if (seen != (1u << NS) - 1u) {
        logs("[ext4t] listing seen="); logu(seen); logs(" getdents results:");
        for (int i = 0; i < ncalls; i++) { logs(" "); logu((uint64_t)(ncalls_n[i] < 0 ? 999 : ncalls_n[i])); }
        logs("\n");
        fail("dir listing missing stable", seen, (uint64_t)ncalls);
    }
    st_add(&c_mdir, 1);
}

static void* th_list(void* arg) {
    (void)arg;
    uint8_t* buf = (uint8_t*)malloc(4096);
    if (!buf) { fail("list malloc", 0, 0); return 0; }
    while (!stop()) list_round(buf, 4096);
    free(buf);
    return 0;
}

// the namespace writer: mkdir and rmdir d0..d5 (both stay under kls)
static void* th_dirchurn(void* arg) {
    (void)arg;
    uint32_t seed = 0x7777u;
    int have[NC] = {0};
    while (!stop()) {
        unsigned k = rng_next(&seed) % NC;
        char p[16]; dpath(p, k);
        if (!have[k]) {
            if (mkdir(p, 0755) != 0) { fail("churn mkdir", (uint64_t)errno, k); break; }
            have[k] = 1;
            st_add(&c_mcreate, 1);
        } else {
            if (rmdir(p) != 0) { fail("churn rmdir", (uint64_t)errno, k); break; }
            have[k] = 0;
            st_add(&c_munlink, 1);
        }
    }
    for (unsigned k = 0; k < NC; k++) if (have[k]) { char p[16]; dpath(p, k); rmdir(p); }
    return 0;
}

// sequential-offset pair: one shared fd, 512-byte chunks, each handed out once
static pthread_barrier_t g_bar;
static int g_seq_fd = -1;
static volatile uint32_t g_seen[256];
static volatile int g_seq_done;   // decided by the leader so both threads leave on the same barrier

static void* th_seq(void* arg) {
    int leader = ((uintptr_t)arg == 0);
    uint8_t buf[512];
    for (;;) {
        if (leader) {
            g_seq_fd = open(SEQ_PATH, O_RDONLY);
            if (g_seq_fd < 0) fail("seq open", (uint64_t)errno, 0);
            st_add(&c_open, 1);
        }
        pthread_barrier_wait(&g_bar);
        if (g_seq_fd >= 0) {
            for (;;) {
                ssize_t r = read(g_seq_fd, buf, sizeof(buf));
                if (r == 0) break;
                if (r != (ssize_t)sizeof(buf)) { fail("seq short", (uint64_t)r, 0); break; }
                uint8_t v = buf[0];
                for (unsigned i = 1; i < sizeof(buf); i++)
                    if (buf[i] != v) { fail("seq mixed chunk", v, i); break; }
                __atomic_add_fetch(&g_seen[v], 1u, __ATOMIC_RELAXED);
                st_add(&c_seqchunk, 1);
                if (g_failed) break;
            }
        }
        pthread_barrier_wait(&g_bar);
        if (leader) {
            for (unsigned b = 0; b < 256; b++) {
                uint32_t want = b < SEQ_SIZE / 512 ? 1u : 0u;
                uint32_t got = __atomic_exchange_n(&g_seen[b], 0u, __ATOMIC_RELAXED);
                if (!g_failed && got != want) fail("seq chunk count", b, got);
            }
            if (g_seq_fd >= 0) close(g_seq_fd);
            g_seq_fd = -1;
            st_add(&c_rounds, 1);
            g_seq_done = stop();
        }
        pthread_barrier_wait(&g_bar);
        if (g_seq_done) break;
    }
    return 0;
}

// writers and the readers of the files they write
static void* th_writer(void* arg) {
    unsigned k = (unsigned)(uintptr_t)arg;
    int fd = open(g_w_path[k], O_RDWR);
    if (fd < 0) { fail("writer open", (uint64_t)errno, k); return 0; }
    uint8_t rec[REC];
    uint32_t idx = 0, ver = 1;
    while (!stop()) {
        rec_fill(rec, idx, ver);
        ssize_t r = write(fd, rec, REC);
        if (r != (ssize_t)REC) { fail("write", (uint64_t)r, (uint64_t)errno); break; }
        st_add(&c_wrec, 1);
        if (++idx >= W_CAP / REC) {
            idx = 0; ver++;
            (void)lseek(fd, 0, SEEK_SET);
            st_add(&c_wrap, 1);
        }
        if ((idx & 7) == 0) sched_yield();
    }
    close(fd);
    return 0;
}

static void wread_round(int fd, unsigned k, uint8_t* buf, uint32_t* seed, uint64_t* last_size, int use_pread) {
    struct stat st;
    if (fstat(fd, &st) != 0) { fail("wread fstat", (uint64_t)errno, k); return; }
    uint64_t sz = (uint64_t)st.st_size;
    st_add(&c_fstat, 1);
    if (sz < *last_size) { fail("size shrank", sz, *last_size); return; }
    *last_size = sz;
    if (sz < REC) { sched_yield(); return; }
    uint32_t nrec = (uint32_t)(sz / REC);
    uint32_t first = rng_next(seed) % nrec;
    uint32_t cnt = 1 + rng_next(seed) % 8;
    if (first + cnt > nrec) cnt = nrec - first;
    uint64_t off = (uint64_t)first * REC;
    ssize_t r;
    if (use_pread) r = pread(fd, buf, (size_t)cnt * REC, (off_t)off);
    else {
        (void)lseek(fd, (off_t)off, SEEK_SET);
        st_add(&c_lseek, 1);
        r = read(fd, buf, (size_t)cnt * REC);
    }
    st_add(&c_wread, 1);
    if (r < 0) { fail("wread errno", (uint64_t)errno, k); return; }
    if ((uint64_t)r < (uint64_t)cnt * REC) {
        // the file only grows, so a read inside the size we saw must come back whole
        fail("wread short", (uint64_t)r, (uint64_t)cnt * REC); return;
    }
    for (uint32_t i = 0; i < cnt; i++) {
        int v = rec_check(buf + (size_t)i * REC, first + i);
        if (v < 0) { fail("wread record torn", k, first + i); return; }
        if (v == 0) st_add(&c_wrec_ok, 1); else st_add(&c_wzero, 1);
    }
}

static void* th_wreader(void* arg) {
    unsigned k = (unsigned)(uintptr_t)arg & 1u;
    int use_pread = ((unsigned)(uintptr_t)arg >> 1) & 1u;
    uint32_t seed = 0x777u + (uint32_t)(uintptr_t)arg * 313u;
    uint8_t* buf = (uint8_t*)malloc(8 * REC);
    int fd = open(g_w_path[k], O_RDONLY);
    if (fd < 0 || !buf) { fail("wreader open", (uint64_t)errno, k); return 0; }
    uint64_t last = 0;
    while (!stop()) wread_round(fd, k, buf, &seed, &last, use_pread);
    close(fd);
    free(buf);
    return 0;
}


// namespace threads: create, rename, unlink, mkdir, rmdir and O_TRUNC.
// Everything lives under /e4d/nsA and /e4d/nsB, since KVFS has no /e4d. File content is
// a self-checking pattern keyed by (tag, length), so a rename, a replace or an unlink
// while open can be checked byte for byte.
#include <stdio.h>
#define NSROOT "/e4d"
static volatile uint64_t c_ns_create, c_ns_rename, c_ns_unlink, c_ns_mkdir, c_ns_rmdir, c_ns_over, c_ns_openunl, c_ns_trunc;

static inline uint8_t ns_byte(uint32_t tag, uint32_t i) { return (uint8_t)(tag * 131u + i * 7u + (i >> 8) * 3u + 1u); }
static int ns_write_file(const char* path, uint32_t tag, uint32_t len, int excl) {
    int fd = open(path, O_CREAT | O_RDWR | (excl ? O_EXCL : 0), 0644);
    if (fd < 0) return -errno;
    uint8_t b[700];
    uint32_t done = 0;
    while (done < len) {
        uint32_t n = len - done > sizeof(b) ? (uint32_t)sizeof(b) : len - done;
        for (uint32_t i = 0; i < n; i++) b[i] = ns_byte(tag, done + i);
        ssize_t w = write(fd, b, n);
        if (w != (ssize_t)n) { int e = errno; close(fd); return -(e ? e : EIO); }
        done += n;
    }
    close(fd);
    return 0;
}
// 0 = file holds exactly (tag,len); >0 = the failure position + 1; -errno = open/read error
static int ns_check_fd(int fd, uint32_t tag, uint32_t len) {
    uint8_t b[700];
    uint32_t done = 0;
    for (;;) {
        ssize_t r = pread(fd, b, sizeof(b), (off_t)done);
        if (r < 0) return -errno;
        if (r == 0) break;
        for (ssize_t i = 0; i < r; i++) if (b[i] != ns_byte(tag, done + (uint32_t)i)) return (int)(done + (uint32_t)i + 1);
        done += (uint32_t)r;
    }
    return done == len ? 0 : (int)(done + 1000000u);
}
static int ns_check_path(const char* path, uint32_t tag, uint32_t len) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -errno;
    int r = ns_check_fd(fd, tag, len);
    close(fd);
    return r;
}
static int g_gone_errno, g_gone_rc;
static int ns_gone(const char* path) { struct stat st; g_gone_rc = stat(path, &st); g_gone_errno = errno; return g_gone_rc != 0 && errno == ENOENT; }

// single-threaded semantics first: errno answers and O_TRUNC.
static void ns_basic(void) {
    char p[96], q[96];
    int r;
    mkdir(NSROOT "/nsA", 0755); mkdir(NSROOT "/nsB", 0755);   // may exist from a previous round
    struct stat st;
    if (stat(NSROOT "/nsA", &st) != 0 || !S_ISDIR(st.st_mode)) { fail("ns dir missing", (uint64_t)errno, 0); return; }
    snprintf(p, sizeof(p), NSROOT "/nsA/basic%d", (int)getpid());
    snprintf(q, sizeof(q), NSROOT "/nsA/basicq%d", (int)getpid());
    unlink(p); unlink(q);
    if ((r = ns_write_file(p, 11, 5000, 1)) != 0) { fail("ns create excl", (uint64_t)-r, 0); return; }
    if (open(p, O_CREAT | O_EXCL | O_RDWR, 0644) >= 0 || errno != EEXIST) { fail("ns O_EXCL on existing", (uint64_t)errno, 0); return; }
    if ((r = ns_check_path(p, 11, 5000)) != 0) { fail("ns content after create", (uint64_t)r, 0); return; }
    // O_TRUNC: size 0, then fresh data
    int fd = open(p, O_WRONLY | O_TRUNC);
    if (fd < 0) { fail("ns O_TRUNC open", (uint64_t)errno, 0); return; }
    if (fstat(fd, &st) != 0 || st.st_size != 0) { fail("ns O_TRUNC size", (uint64_t)st.st_size, 0); close(fd); return; }
    uint8_t b[100];
    for (int i = 0; i < 100; i++) b[i] = ns_byte(12, (uint32_t)i);
    if (write(fd, b, 100) != 100) { fail("ns write after trunc", (uint64_t)errno, 0); close(fd); return; }
    close(fd);
    st_add(&c_ns_trunc, 1);
    if ((r = ns_check_path(p, 12, 100)) != 0) { fail("ns content after trunc", (uint64_t)r, 0); return; }
    // rename
    if (rename(p, q) != 0) { fail("ns rename", (uint64_t)errno, 0); return; }
    if (!ns_gone(p)) { fail("ns rename left old name", 0, 0); return; }
    if ((r = ns_check_path(q, 12, 100)) != 0) { fail("ns content after rename", (uint64_t)r, 0); return; }
    if (rename(p, q) == 0 || errno != ENOENT) { fail("ns rename of missing source", (uint64_t)errno, 0); return; }
    // errno answers
    if (mkdir(NSROOT "/nsA", 0755) == 0 || errno != EEXIST) { fail("ns mkdir existing", (uint64_t)errno, 0); return; }
    if (rmdir(q) == 0 || errno != ENOTDIR) { fail("ns rmdir of a file", (uint64_t)errno, 0); return; }
    if (unlink(NSROOT "/nsA") == 0 || errno != EISDIR) { fail("ns unlink of a dir", (uint64_t)errno, 0); return; }
    if (rmdir(NSROOT "/nsA") == 0 || errno != ENOTEMPTY) { fail("ns rmdir non-empty", (uint64_t)errno, 0); return; }
    if (unlink(NSROOT "/nsA/nothing-here") == 0 || errno != ENOENT) { fail("ns unlink missing", (uint64_t)errno, 0); return; }
    snprintf(p, sizeof(p), NSROOT "/nsA/bd%d", (int)getpid());
    snprintf(q, sizeof(q), NSROOT "/nsA/bd%d/sub", (int)getpid());
    rmdir(q); rmdir(p);
    if (mkdir(p, 0755) != 0 || mkdir(q, 0755) != 0) { fail("ns mkdir tree", (uint64_t)errno, 0); return; }
    if (rename(p, q) == 0 || errno != EINVAL) { fail("ns rename dir into itself", (uint64_t)errno, 0); return; }
    if (rmdir(q) != 0 || rmdir(p) != 0) { fail("ns rmdir tree", (uint64_t)errno, 0); return; }
    snprintf(p, sizeof(p), NSROOT "/nsA/basicq%d", (int)getpid());
    if (unlink(p) != 0) { fail("ns unlink", (uint64_t)errno, 0); return; }
    if (!ns_gone(p)) { fail("ns unlink left the name", 0, 0); return; }
    st_add(&c_ns_create, 1); st_add(&c_ns_rename, 1); st_add(&c_ns_unlink, 1);
}

// create / write / rename in place / rename across the two dirs / read / unlink, two threads at once.
// each thread's names are unique, so every rename and unlink has a known result.
static void* th_ns_churn(void* arg) {
    unsigned k = (unsigned)(uintptr_t)arg & 1u;
    const char* mine = k ? NSROOT "/nsB" : NSROOT "/nsA";
    const char* other = k ? NSROOT "/nsA" : NSROOT "/nsB";
    uint32_t seed = 0xA5A5u + k * 77u;
    char a[96], b[96], c[96];
    for (uint32_t i = 0; !stop(); i++) {
        uint32_t len = 1 + rng_next(&seed) % 3000, tag = 100 + (i & 63);
        snprintf(a, sizeof(a), "%s/c%u_%u", mine, k, i);
        snprintf(b, sizeof(b), "%s/r%u_%u", mine, k, i);
        snprintf(c, sizeof(c), "%s/x%u_%u", other, k, i);
        int r = ns_write_file(a, tag, len, 1);
        if (r) { fail("churn create", (uint64_t)-r, i); break; }
        st_add(&c_ns_create, 1);
        if (rename(a, b) != 0) { fail("churn rename", (uint64_t)errno, i); break; }
        st_add(&c_ns_rename, 1);
        if (!ns_gone(a)) { fail("churn old name present", i, 0); break; }
        if ((r = ns_check_path(b, tag, len)) != 0) { fail("churn read renamed", (uint64_t)(r < 0 ? -r : r), i); break; }
        if (rename(b, c) != 0) { fail("churn rename across", (uint64_t)errno, i); break; }
        st_add(&c_ns_rename, 1);
        if ((r = ns_check_path(c, tag, len)) != 0) { fail("churn read moved", (uint64_t)(r < 0 ? -r : r), i); break; }
        if (unlink(c) != 0) { fail("churn unlink", (uint64_t)errno, i); break; }
        st_add(&c_ns_unlink, 1);
        if (!ns_gone(c)) { fail("churn unlinked name present", i, 0); break; }
    }
    return 0;
}

// mkdir / rmdir trees, a directory moved between parents.
static void* th_ns_tree(void* arg) {
    unsigned k = (unsigned)(uintptr_t)arg & 1u;
    const char* mine = k ? NSROOT "/nsB" : NSROOT "/nsA";
    char t[96], a[112], ab[128], c[112], d[112], dm[128], f[128];
    snprintf(t, sizeof(t), "%s/tree%u", mine, k);
    for (uint32_t i = 0; !stop(); i++) {
        snprintf(a, sizeof(a), "%s/a", t); snprintf(ab, sizeof(ab), "%s/a/b", t);
        snprintf(c, sizeof(c), "%s/c", t); snprintf(d, sizeof(d), "%s/d", t);
        snprintf(dm, sizeof(dm), "%s/a/d2", t); snprintf(f, sizeof(f), "%s/a/b/file", t);
        if (mkdir(t, 0755) != 0) { fail("tree mkdir root", (uint64_t)errno, i); break; }
        if (mkdir(a, 0755) || mkdir(ab, 0755) || mkdir(c, 0755) || mkdir(d, 0755)) { fail("tree mkdir", (uint64_t)errno, i); break; }
        st_add(&c_ns_mkdir, 5);
        int r = ns_write_file(f, 7 + k, 1500, 1);
        if (r) { fail("tree create file", (uint64_t)-r, i); break; }
        if (rmdir(ab) == 0 || errno != ENOTEMPTY) { fail("tree rmdir non-empty", (uint64_t)errno, i); break; }
        if (rename(d, dm) != 0) { fail("tree move dir", (uint64_t)errno, i); break; }
        st_add(&c_ns_rename, 1);
        struct stat st;
        if (stat(d, &st) == 0) { fail("tree old dir name", i, 0); break; }
        if (stat(dm, &st) != 0 || !S_ISDIR(st.st_mode)) { fail("tree moved dir missing", (uint64_t)errno, i); break; }
        if ((r = ns_check_path(f, 7 + k, 1500)) != 0) { fail("tree file content", (uint64_t)(r < 0 ? -r : r), i); break; }
        if (unlink(f) != 0) { fail("tree unlink", (uint64_t)errno, i); break; }
        if (rmdir(dm) || rmdir(ab) || rmdir(c) || rmdir(a) || rmdir(t)) { fail("tree rmdir", (uint64_t)errno, i); break; }
        st_add(&c_ns_rmdir, 5);
    }
    return 0;
}

// rename-over-existing: the writer replaces TARGET with a new version each round; the readers must
// always find the name and see one whole version (never a missing name, a torn or a mixed file).
static volatile uint32_t g_over_ver;
static void* th_ns_over_w(void* arg) {
    (void)arg;
    char tmp[96], tgt[96];
    snprintf(tmp, sizeof(tmp), NSROOT "/nsA/over.tmp");
    snprintf(tgt, sizeof(tgt), NSROOT "/nsA/over.dat");
    unlink(tmp);
    if (ns_write_file(tgt, 1000, 2048, 0) != 0) { fail("over seed", (uint64_t)errno, 0); return 0; }
    __atomic_store_n(&g_over_ver, 1u, __ATOMIC_RELEASE);
    for (uint32_t v = 1; !stop(); v++) {
        unlink(tmp);
        int r = ns_write_file(tmp, 1000 + (v & 255), 1024 + (v % 5) * 700, 1);
        if (r) { fail("over write tmp", (uint64_t)-r, v); break; }
        if (rename(tmp, tgt) != 0) { fail("over rename", (uint64_t)errno, v); break; }
        st_add(&c_ns_over, 1);
        __atomic_store_n(&g_over_ver, v + 1, __ATOMIC_RELEASE);
    }
    return 0;
}
static void* th_ns_over_r(void* arg) {
    (void)arg;
    uint8_t b[4096];
    while (!__atomic_load_n(&g_over_ver, __ATOMIC_ACQUIRE) && !stop()) sched_yield();
    while (!stop()) {
        int fd = open(NSROOT "/nsA/over.dat", O_RDONLY);
        if (fd < 0) { fail("over open (name vanished)", (uint64_t)errno, 0); break; }
        ssize_t n = pread(fd, b, sizeof(b), 0);
        close(fd);
        if (n < 1024) { fail("over short", (uint64_t)n, 0); break; }
        // the first byte names the tag: byte0 = ns_byte(tag, 0) = tag*131 + 1; find the tag that matches the whole file
        int ok = 0;
        for (uint32_t t = 1000; t < 1000 + 256 && !ok; t++) {
            if (b[0] != ns_byte(t, 0)) continue;
            ok = 1;
            for (ssize_t i = 0; i < n; i++) if (b[i] != ns_byte(t, (uint32_t)i)) { ok = 0; break; }
            if (!ok) continue;
        }
        if (!ok) { fail("over torn/mixed file", (uint64_t)n, b[0]); break; }
        st_add(&c_ns_over, 1);
    }
    return 0;
}

// unlink while another thread holds the file open: it must still read the whole old content.
static volatile int g_ou_state;     // 0 idle, 1 file open+ready, 2 unlinked, 3 reader done
static void* th_ns_ou_reader(void* arg) {
    (void)arg;
    char p[96];
    for (uint32_t i = 0; !stop(); i++) {
        snprintf(p, sizeof(p), NSROOT "/nsB/ou%u", i);
        uint32_t len = 2000 + (i % 4) * 1500, tag = 200 + (i & 31);
        int r = ns_write_file(p, tag, len, 1);
        if (r) { fail("ou create", (uint64_t)-r, i); break; }
        int fd = open(p, O_RDONLY);
        if (fd < 0) { fail("ou open", (uint64_t)errno, i); break; }
        __atomic_store_n(&g_ou_state, 1, __ATOMIC_RELEASE);
        while (__atomic_load_n(&g_ou_state, __ATOMIC_ACQUIRE) != 2 && !stop()) sched_yield();
        if (__atomic_load_n(&g_ou_state, __ATOMIC_ACQUIRE) != 2) { close(fd); unlink(p); break; }   // deadline before the unlink happened
        r = ns_check_fd(fd, tag, len);
        if (r) { fail("ou read after unlink", (uint64_t)(r < 0 ? -r : r), i); close(fd); break; }
        if (!ns_gone(p)) { fail("ou name still present", i, (uint64_t)g_gone_rc * 1000u + (uint64_t)g_gone_errno); close(fd); break; }
        close(fd);
        st_add(&c_ns_openunl, 1);
        __atomic_store_n(&g_ou_state, 3, __ATOMIC_RELEASE);
        while (__atomic_load_n(&g_ou_state, __ATOMIC_ACQUIRE) == 3 && !stop()) sched_yield();
    }
    __atomic_store_n(&g_ou_state, 9, __ATOMIC_RELEASE);
    return 0;
}
static void* th_ns_ou_unlinker(void* arg) {
    (void)arg;
    char p[96];
    for (uint32_t i = 0; !stop(); i++) {
        while (__atomic_load_n(&g_ou_state, __ATOMIC_ACQUIRE) != 1 && !stop()) sched_yield();
        if (stop()) break;
        snprintf(p, sizeof(p), NSROOT "/nsB/ou%u", i);
        if (unlink(p) != 0) { fail("ou unlink", (uint64_t)errno, i); break; }
        st_add(&c_ns_unlink, 1);
        __atomic_store_n(&g_ou_state, 2, __ATOMIC_RELEASE);
        while (__atomic_load_n(&g_ou_state, __ATOMIC_ACQUIRE) == 2 && !stop()) sched_yield();
        __atomic_store_n(&g_ou_state, 0, __ATOMIC_RELEASE);
    }
    return 0;
}


// rename over, against an exec reader. The kernel loads an elf with Ext4::ReadWholeFile (no fd), so
// the loader has to pin the inode. Once the last reference frees its data blocks, a binary replaced
// under a running exec must not hand the loader recycled blocks.
#include <spawn.h>
static volatile uint64_t c_ns_exec;
static volatile uint32_t g_ex_ready;
static int ns_tiny_elf(const char* path, uint32_t ver) {
    // a 32-bit static ELF: the kernel's ext4 exec path (ReadWholeFile + the i386 loader); an elf64
    // would go through ld-kurono, which only reads KVFS. exit status = 1 + ver % 200.
    uint8_t b[4096];
    memset(b, 0, sizeof(b));
    uint32_t total = 0x54 + 12 + (ver % 7) * 500;
    b[0] = 0x7f; b[1] = 'E'; b[2] = 'L'; b[3] = 'F'; b[4] = 1; b[5] = 1; b[6] = 1;
    b[16] = 2; b[18] = 3; b[20] = 1;                           // ET_EXEC, i386, EV_CURRENT
    uint32_t entry = 0x08048054, phoff = 52;
    memcpy(b + 24, &entry, 4); memcpy(b + 28, &phoff, 4);
    b[40] = 52; b[42] = 32; b[44] = 1;                         // ehsize, phentsize, phnum
    uint32_t pt = 1, off = 0, va = 0x08048000, fsz = total, pf = 5, al = 0x1000;
    memcpy(b + 52, &pt, 4); memcpy(b + 56, &off, 4); memcpy(b + 60, &va, 4); memcpy(b + 64, &va, 4);
    memcpy(b + 68, &fsz, 4); memcpy(b + 72, &fsz, 4); memcpy(b + 76, &pf, 4); memcpy(b + 80, &al, 4);
    uint8_t code[9] = { 0xbb, 0, 0, 0, 0, 0xb8, 1, 0, 0 };    // mov ebx,status; mov eax,1 ...
    uint32_t st = 1 + (ver % 200); memcpy(code + 1, &st, 4);
    memcpy(b + 0x54, code, 9);
    b[0x54 + 9] = 0; b[0x54 + 10] = 0xcd; b[0x54 + 11] = 0x80;  // (eax high bytes) int 0x80
    int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0755);
    if (fd < 0) return -errno;
    ssize_t w = write(fd, b, total);
    close(fd);
    return w == (ssize_t)total ? 0 : -EIO;
}
static void* th_ns_exec_w(void* arg) {
    (void)arg;
    const char* tmp = NSROOT "/nsA/tiny.tmp";
    const char* tgt = NSROOT "/nsA/tiny";
    unlink(tmp);
    if (ns_tiny_elf(tgt, 0) != 0) { fail("exec seed", (uint64_t)errno, 0); return 0; }
    __atomic_store_n(&g_ex_ready, 1u, __ATOMIC_RELEASE);
    for (uint32_t v = 1; !stop(); v++) {
        unlink(tmp);
        int r = ns_tiny_elf(tmp, v);
        if (r) { fail("exec write tmp", (uint64_t)-r, v); break; }
        if (rename(tmp, tgt) != 0) { fail("exec rename", (uint64_t)errno, v); break; }
        usleep(2000);
    }
    return 0;
}
static void* th_ns_exec_r(void* arg) {
    (void)arg;
    while (!__atomic_load_n(&g_ex_ready, __ATOMIC_ACQUIRE) && !stop()) sched_yield();
    char* av[2] = { (char*)NSROOT "/nsA/tiny", 0 };
    extern char** environ;
    while (!stop()) {
        pid_t pid;
        int rc = posix_spawn(&pid, av[0], 0, 0, av, environ);
        if (rc != 0) { fail("exec spawn", (uint64_t)rc, 0); break; }
        int st = 0;
        if (waitpid(pid, &st, 0) != pid) { fail("exec wait", (uint64_t)errno, 0); break; }
        if (!WIFEXITED(st) || WEXITSTATUS(st) < 1 || WEXITSTATUS(st) > 200) { fail("exec torn version", (uint64_t)st, 0); break; }
        st_add(&c_ns_exec, 1);
    }
    return 0;
}

// a stress test for ext4 writes with the big lock released. a writer verifies its
// own records, threads write disjoint ranges of one file, and appenders grow a file
// in whole records (skipped under kurono.kls.ext4wr=global). a final fill checks ENOSPC.
#define WRDIR NSROOT "/wr"
#define XW_RECS 640u               // 320 KB: past 12 direct + 256 single-indirect 1 KB blocks
#define XP_N 3
#define XP_RECS 96u                // per pwrite thread
#define XA_N 2
static volatile uint64_t c_xw, c_xwpass, c_xp, c_xppass, c_xa, c_xar, c_xfill_mb, c_xenospc;
static volatile int g_xa_on;       // O_APPEND honoured (probed in main)
static volatile int g_xa_done;
static volatile uint32_t g_xa_cnt[XA_N];
static int g_xp_fd = -1, g_xa_fd = -1;   // shared by the pwrite threads / the appenders + their reader

static void* th_xw(void* arg) {
    unsigned k = (unsigned)(uintptr_t)arg;
    char p[64];
    snprintf(p, sizeof(p), WRDIR "/xw%u.dat", k);
    int fd = open(p, O_CREAT | O_TRUNC | O_RDWR, 0644);
    if (fd < 0) { fail("xw open", (uint64_t)errno, k); return 0; }
    uint8_t* b = (uint8_t*)malloc(XW_RECS * REC);
    if (!b) { fail("xw malloc", 0, k); close(fd); return 0; }
    uint32_t ver = 1 + k * 1000u;
    while (!stop()) {
        if (lseek(fd, 0, SEEK_SET) != 0) { fail("xw lseek", (uint64_t)errno, k); break; }
        for (uint32_t i = 0; i < XW_RECS && !stop(); i++) {
            rec_fill(b, i, ver);
            ssize_t r = write(fd, b, REC);
            if (r != (ssize_t)REC) { fail("xw write", (uint64_t)r, (uint64_t)errno); goto out; }
            st_add(&c_xw, 1);
            if ((i & 15) == 0) sched_yield();
        }
        if (stop()) break;
        struct stat st;
        if (fstat(fd, &st) != 0 || (uint64_t)st.st_size != (uint64_t)XW_RECS * REC) { fail("xw size", (uint64_t)st.st_size, k); break; }
        ssize_t r = pread(fd, b, (size_t)XW_RECS * REC, 0);
        if (r != (ssize_t)(XW_RECS * REC)) { fail("xw readback", (uint64_t)r, (uint64_t)errno); break; }
        for (uint32_t i = 0; i < XW_RECS; i++) {
            const uint32_t* w = (const uint32_t*)(b + (size_t)i * REC);
            if (rec_check(b + (size_t)i * REC, i) != 0 || w[2] != ver) { fail("xw record", k, i); goto out; }
        }
        st_add(&c_xwpass, 1);
        ver++;
    }
out:
    free(b);
    close(fd);
    return 0;
}

static void* th_xp(void* arg) {
    unsigned k = (unsigned)(uintptr_t)arg;
    int fd = g_xp_fd;
    uint8_t rec[REC];
    uint8_t* rb = (uint8_t*)malloc(XP_RECS * REC);
    if (!rb) { fail("xp malloc", 0, k); return 0; }
    uint32_t seed = 0x5150u + k * 77u, ver = 1;
    const uint32_t base = k * XP_RECS;
    while (!stop()) {
        // a step coprime to 96 (= 2^5 * 3) visits every record of the range once, scrambled
        static const uint32_t steps[8] = { 1, 5, 7, 11, 13, 17, 19, 23 };
        uint32_t start = rng_next(&seed) % XP_RECS, step = steps[rng_next(&seed) % 8];
        for (uint32_t j = 0; j < XP_RECS && !stop(); j++) {
            uint32_t i = (start + j * step) % XP_RECS;
            rec_fill(rec, base + i, ver);
            ssize_t r = pwrite(fd, rec, REC, (off_t)(base + i) * REC);
            if (r != (ssize_t)REC) { fail("xp pwrite", (uint64_t)r, (uint64_t)errno); goto out; }
            st_add(&c_xp, 1);
        }
        if (stop()) break;
        ssize_t r = pread(fd, rb, (size_t)XP_RECS * REC, (off_t)base * REC);
        if (r != (ssize_t)(XP_RECS * REC)) { fail("xp readback", (uint64_t)r, (uint64_t)errno); break; }
        for (uint32_t i = 0; i < XP_RECS; i++) {
            const uint32_t* w = (const uint32_t*)(rb + (size_t)i * REC);
            if (rec_check(rb + (size_t)i * REC, base + i) != 0 || w[2] != ver) { fail("xp record", k, i); goto out; }
        }
        st_add(&c_xppass, 1);
        ver++;
        sched_yield();
    }
out:
    free(rb);
    return 0;
}

// append record: idx field = (writer << 24) | seq, so rec_check validates it in place
static void* th_xa(void* arg) {
    unsigned k = (unsigned)(uintptr_t)arg;
    int fd = g_xa_fd;
    uint8_t rec[REC];
    uint32_t seq = 0;
    while (!stop() && seq < 20000u) {
        rec_fill(rec, (k << 24) | seq, 7);
        ssize_t r = write(fd, rec, REC);
        if (r != (ssize_t)REC) { fail("xa write", (uint64_t)r, (uint64_t)errno); break; }
        seq++;
        st_add(&c_xa, 1);
        if ((seq & 7) == 0) sched_yield();
    }
    g_xa_cnt[k] = seq;
    return 0;
}

static void* th_xar(void* arg) {
    (void)arg;
    int fd = g_xa_fd;   // pread on the appenders' O_RDWR|O_APPEND fd: positional, no offset
    uint8_t* b = (uint8_t*)malloc(8 * REC);
    uint64_t last = 0;
    while (b && !g_xa_done && !g_failed) {
        struct stat st;
        if (fstat(fd, &st) != 0) { fail("xar fstat", (uint64_t)errno, 0); break; }
        uint64_t sz = (uint64_t)st.st_size;
        if (sz < last) { fail("xa size shrank", sz, last); break; }
        if (sz % REC) { fail("xa size not whole records", sz, 0); break; }
        last = sz;
        if (sz >= REC) {
            uint64_t n = sz / REC, first = n > 8 ? n - 8 : 0;
            ssize_t r = pread(fd, b, (size_t)(n - first) * REC, (off_t)(first * REC));
            if (r != (ssize_t)((n - first) * REC)) { fail("xar short", (uint64_t)r, (n - first) * REC); break; }
            for (uint64_t i = 0; i < n - first; i++) {
                const uint32_t* w = (const uint32_t*)(b + i * REC);
                if (rec_check(b + i * REC, w[1]) != 0 || (w[1] >> 24) >= XA_N) { fail("xa record torn", first + i, w[1]); goto out; }
            }
        }
        st_add(&c_xar, 1);
        sched_yield();
    }
out:
    free(b);
    return 0;
}

static void xa_verify(void) {
    int fd = open(WRDIR "/xa.dat", O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0) { fail("xa verify open", (uint64_t)errno, 0); return; }
    uint64_t want = 0;
    for (unsigned k = 0; k < XA_N; k++) want += g_xa_cnt[k];
    if ((uint64_t)st.st_size != want * REC) { fail("xa total", (uint64_t)st.st_size, want * REC); close(fd); return; }
    uint32_t next[XA_N] = {0};
    uint8_t* b = (uint8_t*)malloc(64 * REC);
    for (uint64_t at = 0; b && at < want; ) {
        uint64_t n = want - at < 64 ? want - at : 64;
        if (pread(fd, b, (size_t)n * REC, (off_t)(at * REC)) != (ssize_t)(n * REC)) { fail("xa verify read", at, 0); break; }
        for (uint64_t i = 0; i < n; i++) {
            const uint32_t* w = (const uint32_t*)(b + i * REC);
            uint32_t k = w[1] >> 24, seq = w[1] & 0xFFFFFFu;
            if (rec_check(b + i * REC, w[1]) != 0 || k >= XA_N || seq != next[k]) { fail("xa order", at + i, w[1]); at = want; break; }
            next[k]++;
        }
        at += n;
    }
    free(b);
    close(fd);
}

// O_APPEND probe: two appending fds, two writes; honoured means "ab" at the end
static int xa_probe(void) {
    int f0 = open(WRDIR "/xa.dat", O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (f0 < 0) return -1;
    close(f0);
    int f1 = open(WRDIR "/xa.dat", O_WRONLY | O_APPEND), f2 = open(WRDIR "/xa.dat", O_WRONLY | O_APPEND);
    int ok = f1 >= 0 && f2 >= 0 && write(f1, "a", 1) == 1 && write(f2, "b", 1) == 1;
    if (f1 >= 0) close(f1);
    if (f2 >= 0) close(f2);
    char c[4] = {0};
    int f3 = open(WRDIR "/xa.dat", O_RDONLY);
    ok = ok && f3 >= 0 && pread(f3, c, 4, 0) == 2 && c[0] == 'a' && c[1] == 'b';
    if (f3 >= 0) close(f3);
    f0 = open(WRDIR "/xa.dat", O_TRUNC | O_WRONLY);   // empty again for the appenders
    if (f0 >= 0) close(f0);
    return ok;
}

// fill the volume: the write that fails part way is the abort path
static void x_fill(void) {
    int fd = open(WRDIR "/xfill.dat", O_CREAT | O_TRUNC | O_RDWR, 0644);
    if (fd < 0) { fail("xfill open", (uint64_t)errno, 0); return; }
    const size_t CH = 256 * 1024;
    uint8_t* b = (uint8_t*)malloc(CH);
    if (!b) { fail("xfill malloc", 0, 0); close(fd); return; }
    uint64_t total = 0;
    int err = 0;
    uint64_t t0 = now_ms();
    for (int i = 0; i < 4096; i++) {
        for (size_t j = 0; j < CH; j++) b[j] = pat_at(3, total + j);
        ssize_t r = write(fd, b, CH);
        if (r < 0) { err = errno; break; }
        total += (uint64_t)r;
        if ((size_t)r < CH) {
            r = write(fd, b, CH);    // the next one must fail now
            if (r >= 0) { fail("xfill write after short", (uint64_t)r, 0); break; }
            err = errno;
            break;
        }
        if (now_ms() - t0 > 240000) { fail("xfill too slow", total, 0); break; }
    }
    if (!g_failed) {
        if (err == ENOSPC) st_add(&c_xenospc, 1);
        else if (err == 0) fail("xfill never failed", total, 0);
        struct stat st;
        if (fstat(fd, &st) != 0 || (uint64_t)st.st_size != total) fail("xfill size", (uint64_t)st.st_size, total);
        else if (total >= 4096) {
            if (pread(fd, b, 4096, (off_t)(total - 4096)) != 4096 || pat_check(3, total - 4096, b, 4096) != 0)
                fail("xfill tail", total, 0);
        }
        logs("[ext4t] fill bytes="); logu(total); logs(" errno="); logu((uint64_t)err); logs(" ms="); logu(now_ms() - t0); logs("\n");
        c_xfill_mb = total >> 20;
    }
    free(b);
    close(fd);
    if (unlink(WRDIR "/xfill.dat") != 0) fail("xfill unlink", (uint64_t)errno, 0);
}

static int child_main(void) {
    uint32_t seed = 0xC0FFEEu ^ (uint32_t)getpid();
    uint8_t* buf = (uint8_t*)malloc(41000);
    int wfd = open(g_w_path[0], O_RDONLY);
    if (!buf || wfd < 0) { fail("child setup", (uint64_t)errno, 0); return 1; }
    uint64_t last = 0;
    unsigned n = 0;
    int pfd[NPAT];
    for (unsigned i = 0; i < NPAT; i++) {
        pfd[i] = open(g_pat_path[i], O_RDONLY);
        if (pfd[i] < 0) { fail("child open", (uint64_t)errno, i); return 1; }
    }
    while (!stop()) {
        switch (n++ % 3) {
        case 0: { unsigned id = rng_next(&seed) % NPAT; pread_round(pfd[id], id, buf, &seed); break; }
        case 1: { unsigned mr = rng_next(&seed); if (mr & 1) meta_stable((mr >> 4) % NS, buf); else fd_round(mr % NPAT, buf, &seed); break; }
        default: wread_round(wfd, 0, buf, &seed, &last, (n >> 2) & 1); break;
        }
    }
    return g_failed ? 1 : 0;
}

// [EXT4UBENCH]: throughput through the Linux syscalls, the way a program sees ext4.
// boot: kurono.ext4test=1 kurono.ext4test.bench=1 -> the runner passes argv "bench".
// same phases as the kernel [EXT4BENCH]; scratch dir /e4d/ubench, removed at the end. it must
// sit under /e4d: a brand-new top-level name would land on the kvfs root (only a path whose
// parent kvfs does not know goes to ext4), and the numbers would not be ext4's.
// the kernel runner prints one [EXT4UBENCH] dev line from Ext4Bench, since only it can see
// the block-device call counters (a user process cannot).
#define UB_DIR "/e4d/ubench"
#define UB_SEQ_BYTES (32u * 1024u * 1024u)
#define UB_SMALL_N 512
#define UB_SMALL_BYTES 512u
#define UB_RAND_N 2000
#define UB_APPEND_N 1000
#define UB_APPEND_BYTES 4096u

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)(ts.tv_nsec / 1000);
}
static void ub_fixed3(const char* label, uint64_t v_x1000, const char* unit) {
    logs(label);
    logu(v_x1000 / 1000);
    logs(".");
    unsigned frac = (unsigned)(v_x1000 % 1000);
    if (frac < 100) logs("0");
    if (frac < 10) logs("0");
    logu(frac);
    logs(" ");
    logs(unit);
    logs("\n");
}
static uint64_t ub_mbps_x1000(uint64_t bytes, uint64_t us) {
    if (!us) us = 1;
    return (bytes * 1000ull) / us;
}
static uint64_t ub_ops_per_s(uint64_t ops, uint64_t us) {
    if (!us) us = 1;
    return (ops * 1000000ull) / us;
}
static void ub_name(char* path, const char* pre, int v) {
    int p = 0;
    for (int k = 0; pre[k]; k++) path[p++] = pre[k];
    char d[8];
    int dl = 0;
    if (v == 0) d[dl++] = '0';
    while (v) { d[dl++] = (char)('0' + v % 10); v /= 10; }
    for (int k = dl - 1; k >= 0; k--) path[p++] = d[k];
    path[p] = 0;
}

static int ubench_main(void) {
    logs("[EXT4UBENCH] begin\n");
    uint8_t* payload = (uint8_t*)malloc(UB_SEQ_BYTES);
    uint8_t* rbuf = (uint8_t*)malloc(128u * 1024u);
    uint8_t b4[4096];
    if (!payload || !rbuf) {
        logs("[EXT4UBENCH] FAIL alloc\n");
        free(payload); free(rbuf);
        return 1;
    }
    for (uint32_t i = 0; i < UB_SEQ_BYTES; i++) payload[i] = (uint8_t)(i * 2654435761u >> 24);

    int ok = 1;
    if (mkdir(UB_DIR, 0755) != 0 && errno != EEXIST) { logs("[EXT4UBENCH] FAIL mkdir\n"); ok = 0; }
    char path[64];
    snprintf(path, sizeof(path), UB_DIR "/seq.bin");

    // 32 MiB sequential write in 1 MiB write() calls, then fsync
    uint64_t done = 0, t0, t1;
    int fd = ok ? open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644) : -1;
    if (fd < 0) {
        if (ok) logs("[EXT4UBENCH] FAIL seq create\n");
        ok = 0;
    } else {
        const uint32_t WCH = 1024u * 1024u;
        t0 = now_us();
        while (done < UB_SEQ_BYTES) {
            ssize_t w = write(fd, payload + done, WCH);
            if (w <= 0) { logs("[EXT4UBENCH] FAIL seq write\n"); ok = 0; break; }
            done += (uint64_t)w;
        }
        if (fsync(fd) != 0) { logs("[EXT4UBENCH] FAIL fsync\n"); ok = 0; }
        close(fd);
        t1 = now_us();
        ub_fixed3("[EXT4UBENCH] seq write: ", ub_mbps_x1000(done, t1 - t0), "MB/s");
    }

    // 32 MiB sequential read in 128 KiB calls (the 4K pass below verifies every byte)
    if (ok) {
        const uint32_t RCH = 128u * 1024u;
        uint64_t rd = 0;
        fd = open(path, O_RDONLY);
        if (fd < 0) { logs("[EXT4UBENCH] FAIL seq open\n"); ok = 0; }
        else {
            t0 = now_us();
            while (rd < UB_SEQ_BYTES) {
                ssize_t r = read(fd, rbuf, RCH);
                if (r <= 0) { logs("[EXT4UBENCH] FAIL seq read\n"); ok = 0; break; }
                rd += (uint64_t)r;
            }
            t1 = now_us();
            close(fd);
            ub_fixed3("[EXT4UBENCH] seq read 128K: ", ub_mbps_x1000(rd, t1 - t0), "MB/s");
        }
    }

    // same file, 4 KiB read() calls, verified byte for byte
    if (ok) {
        uint64_t rd = 0, bad = 0;
        fd = open(path, O_RDONLY);
        if (fd < 0) { logs("[EXT4UBENCH] FAIL seq open4k\n"); ok = 0; }
        else {
            t0 = now_us();
            while (rd < UB_SEQ_BYTES) {
                ssize_t r = read(fd, b4, sizeof(b4));
                if (r <= 0) { logs("[EXT4UBENCH] FAIL seq read4k\n"); ok = 0; break; }
                for (ssize_t i = 0; i < r; i++)
                    if (b4[i] != payload[rd + (uint64_t)i]) { bad++; break; }
                rd += (uint64_t)r;
            }
            t1 = now_us();
            close(fd);
            ub_fixed3("[EXT4UBENCH] seq read 4K: ", ub_mbps_x1000(rd, t1 - t0), "MB/s");
            logs("[EXT4UBENCH] seq read verify="); logs(bad ? "MISMATCH" : "OK"); logs("\n");
            if (bad) ok = 0;
        }
    }

    // 512 small files: create + 512 B write + close
    int made = 0;
    if (ok) {
        t0 = now_us();
        for (int i = 0; i < UB_SMALL_N; i++) {
            ub_name(path, UB_DIR "/f", i);
            fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
            if (fd < 0) { logs("[EXT4UBENCH] FAIL small create\n"); ok = 0; break; }
            if (write(fd, payload, UB_SMALL_BYTES) != (ssize_t)UB_SMALL_BYTES) {
                logs("[EXT4UBENCH] FAIL small write\n"); close(fd); ok = 0; break;
            }
            close(fd);
            made++;
        }
        t1 = now_us();
        logs("[EXT4UBENCH] small files: "); logu((uint64_t)made); logs(" created (512 B each) in ");
        logu((t1 - t0) / 1000); logs(" ms, ");
        logu(ub_ops_per_s((uint64_t)made, t1 - t0)); logs(" files/s\n");
        if (made != UB_SMALL_N) ok = 0;
    }

    // 2000 random small-file open/read/close
    if (ok) {
        uint32_t seed = 0x12345678u;
        uint64_t bad = 0;
        t0 = now_us();
        for (int i = 0; i < UB_RAND_N; i++) {
            seed = seed * 1103515245u + 12345u;
            int id = (int)((seed >> 8) % UB_SMALL_N);
            ub_name(path, UB_DIR "/f", id);
            fd = open(path, O_RDONLY);
            if (fd < 0) { bad++; continue; }
            ssize_t r = read(fd, b4, UB_SMALL_BYTES);
            close(fd);
            if (r != (ssize_t)UB_SMALL_BYTES) { bad++; continue; }
            for (uint32_t j = 0; j < UB_SMALL_BYTES; j++)
                if (b4[j] != payload[j]) { bad++; break; }
        }
        t1 = now_us();
        logs("[EXT4UBENCH] small random read: "); logu(ub_ops_per_s(UB_RAND_N, t1 - t0));
        logs(" IOPS ("); logu(UB_RAND_N); logs(" x 512 B, bad="); logu(bad); logs(")\n");
        if (bad) ok = 0;
    }

    // profile split for the small random read: stat only (path walk + inode), open+close only
    // (stat plus the kvfs try and the fd table), and pread on pre-opened fds (the read syscall
    // alone). the driver has few fd slots, so pread reuses 4.
    if (ok) {
        uint32_t seed = 0x3333u;
        uint64_t nok = 0;
        t0 = now_us();
        for (int i = 0; i < UB_RAND_N; i++) {
            seed = seed * 1103515245u + 12345u;
            ub_name(path, UB_DIR "/f", (int)((seed >> 8) % UB_SMALL_N));
            struct stat st;
            if (stat(path, &st) == 0) nok++;
        }
        t1 = now_us();
        logs("[EXT4UBENCH] stat 512B: "); logu(ub_ops_per_s(nok, t1 - t0)); logs(" ops/s\n");

        seed = 0x4444u; nok = 0;
        t0 = now_us();
        for (int i = 0; i < UB_RAND_N; i++) {
            seed = seed * 1103515245u + 12345u;
            ub_name(path, UB_DIR "/f", (int)((seed >> 8) % UB_SMALL_N));
            int ofd = open(path, O_RDONLY);
            if (ofd >= 0) { close(ofd); nok++; }
        }
        t1 = now_us();
        logs("[EXT4UBENCH] open+close: "); logu(ub_ops_per_s(nok, t1 - t0)); logs(" ops/s\n");

        int pfds[4] = { -1, -1, -1, -1 };
        for (int k = 0; k < 4; k++) { ub_name(path, UB_DIR "/f", k); pfds[k] = open(path, O_RDONLY); }
        if (pfds[0] >= 0) {
            seed = 0x5555u; nok = 0;
            t0 = now_us();
            for (int i = 0; i < UB_RAND_N; i++) {
                seed = seed * 1103515245u + 12345u;
                int k = (int)((seed >> 8) & 3);
                if (pfds[k] >= 0 && pread(pfds[k], b4, UB_SMALL_BYTES, 0) == (ssize_t)UB_SMALL_BYTES) nok++;
            }
            t1 = now_us();
            logs("[EXT4UBENCH] pread 512B: "); logu(ub_ops_per_s(nok, t1 - t0)); logs(" ops/s\n");
        }
        for (int k = 0; k < 4; k++) if (pfds[k] >= 0) close(pfds[k]);

        // near-pure syscall overhead: lseek(SEEK_CUR) is one syscall whose whole body is an fd
        // lookup + reading the offset (getpid is vDSO-served here, so it timed nothing).
        // subtract it from pread/stat/open to split dispatch from filesystem work.
        int lfd2 = open(path, O_RDONLY);
        if (lfd2 >= 0) {
            t0 = now_us();
            for (int i = 0; i < UB_RAND_N; i++) (void)lseek(lfd2, 0, SEEK_CUR);
            t1 = now_us();
            logs("[EXT4UBENCH] lseek: "); logu(ub_ops_per_s(UB_RAND_N, t1 - t0)); logs(" ops/s\n");
            close(lfd2);
        }
    }

    // readdir + stat of all entries
    if (ok) {
        char dbuf[4096];
        uint64_t entries = 0;
        fd = open(UB_DIR, O_RDONLY | O_DIRECTORY);
        t0 = now_us();
        long n;
        while (fd >= 0 && (n = syscall(SYS_getdents64, fd, dbuf, sizeof(dbuf))) > 0) {
            long o = 0;
            while (o < n) {
                struct e4_dirent64* de = (struct e4_dirent64*)(dbuf + o);
                if (de->d_reclen < 20 || o + de->d_reclen > n) { o = n; break; }
                entries++;
                o += de->d_reclen;
            }
        }
        t1 = now_us();
        if (fd >= 0) close(fd);
        uint64_t seen = 0, st0 = now_us();
        for (int i = 0; i < UB_SMALL_N; i++) {
            ub_name(path, UB_DIR "/f", i);
            struct stat st;
            if (stat(path, &st) == 0) seen++;
        }
        uint64_t st1 = now_us();
        logs("[EXT4UBENCH] dir listing: "); logu(entries); logs(" entries in "); logu(t1 - t0);
        logs(" us, stat "); logu(seen); logs(" in "); logu(st1 - st0); logs(" us\n");
        if (seen != UB_SMALL_N) ok = 0;
    }

    // 1000 x 4 KiB appends
    if (ok) {
        snprintf(path, sizeof(path), UB_DIR "/app.log");
        fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
        int k = 0;
        if (fd < 0) { logs("[EXT4UBENCH] FAIL append open\n"); ok = 0; }
        else {
            t0 = now_us();
            for (; k < UB_APPEND_N; k++)
                if (write(fd, payload + (uint32_t)k * UB_APPEND_BYTES, UB_APPEND_BYTES) != (ssize_t)UB_APPEND_BYTES)
                    break;
            t1 = now_us();
            struct stat st;
            int szok = fstat(fd, &st) == 0 && (uint64_t)st.st_size == (uint64_t)k * UB_APPEND_BYTES;
            close(fd);
            logs("[EXT4UBENCH] append 4K: "); logu((uint64_t)k); logs(" in "); logu((t1 - t0) / 1000);
            logs(" ms, "); logu(ub_ops_per_s((uint64_t)k, t1 - t0)); logs(" ops/s\n");
            if (k != UB_APPEND_N || !szok) ok = 0;
        }
    }

    // /dev/zero (SMAP): 8 x 1 MiB reads into a user buffer, verify zeros, write them to an
    // ext4 file, read the file back. the old kernel memset'd the caller's buffer with no AC
    // window, which panicked with SMAP on. payload is clobbered here, after its last use.
    if (ok) {
        snprintf(path, sizeof(path), UB_DIR "/zero.bin");
        int zfd = open("/dev/zero", O_RDONLY);
        int ofd = (zfd >= 0) ? open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644) : -1;
        if (zfd < 0 || ofd < 0) { logs("[EXT4UBENCH] FAIL devzero open\n"); ok = 0; }
        else {
            const uint32_t ZCH = 1024u * 1024u;
            uint64_t zr = 0, zbad = 0;
            for (int i = 0; ok && i < 8; i++) {
                ssize_t r = read(zfd, payload, ZCH);
                if (r != (ssize_t)ZCH) { logs("[EXT4UBENCH] FAIL devzero read\n"); ok = 0; break; }
                for (ssize_t j = 0; j < r; j++) if (payload[j]) { zbad++; break; }
                if (write(ofd, payload, (size_t)r) != r) { logs("[EXT4UBENCH] FAIL devzero write\n"); ok = 0; break; }
                zr += (uint64_t)r;
            }
            close(zfd);
            close(ofd);
            if (ok) {
                int rfd = open(path, O_RDONLY);
                uint64_t rr = 0;
                if (rfd < 0) { logs("[EXT4UBENCH] FAIL devzero reopen\n"); ok = 0; }
                else {
                    for (;;) {
                        ssize_t r = read(rfd, payload, ZCH);
                        if (r < 0) { ok = 0; break; }
                        if (r == 0) break;
                        for (ssize_t j = 0; j < r; j++) if (payload[j]) { zbad++; break; }
                        rr += (uint64_t)r;
                    }
                    close(rfd);
                    if (rr != zr) ok = 0;
                }
            }
            logs("[EXT4UBENCH] devzero: "); logu(zr); logs(" bytes read+written+read back, bad=");
            logu(zbad); logs("\n");
            if (zbad) ok = 0;
        }
    }

    // unlink everything (also the cleanup when a phase aborted early)
    t0 = now_us();
    int removed = 0;
    for (int i = 0; i < UB_SMALL_N; i++) {
        ub_name(path, UB_DIR "/f", i);
        if (unlink(path) == 0) removed++;
    }
    if (unlink(UB_DIR "/seq.bin") == 0) removed++;
    if (unlink(UB_DIR "/app.log") == 0) removed++;
    if (unlink(UB_DIR "/zero.bin") == 0) removed++;
    if (rmdir(UB_DIR) != 0) ok = 0;
    t1 = now_us();
    logs("[EXT4UBENCH] unlink: "); logu((uint64_t)removed); logs(" files + rmdir in ");
    logu((t1 - t0) / 1000); logs(" ms, ");
    logu(ub_ops_per_s((uint64_t)removed, t1 - t0)); logs(" files/s\n");

    free(rbuf);
    free(payload);
    logs(ok ? "[EXT4UBENCH] verify all OK\n" : "[EXT4UBENCH] verify FAILED\n");
    logs("[EXT4UBENCH] end\n");
    return ok ? 0 : 1;
}

// mount-table phase (datafs mount worker): mounts the volume subtrees /mntt_home
// at /home and /mntt_home2 at /mntt2 through mount(2), then checks the boundary,
// canonical "..", symlink re-entry, EXDEV, getdents, st_dev/st_ino, statfs,
// two-process O_APPEND and a 1000-file directory.  The image builder creates the
// subtrees and the /home/link_out -> /homework/kv.txt symlink.
static int mnt_fail(const char* what) {
    logs("MOUNTTEST: FAIL "); logs(what); logs(" errno="); logu((uint64_t)errno); logs("\n");
    return -1;
}
static int mnt_read_file(const char* path, char* buf, size_t cap) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, cap);
    close(fd);
    return (int)n;
}
static int mount_phase(void) {
    // the mkfstest volume has the /e4d fixture but not the mount fixture: skip
    // with a clear line instead of failing on a volume where /mntt_home is absent.
    {
        struct stat fx;
        if (stat("/mntt_home", &fx) != 0 || !S_ISDIR(fx.st_mode) ||
            stat("/mntt_home2", &fx) != 0 || !S_ISDIR(fx.st_mode) ||
            lstat("/mntt_home/link_out", &fx) != 0) {
            logs("MOUNTTEST: SKIP (no mount fixture: /mntt_home /mntt_home2 /mntt_home/link_out)\n");
            return 0;
        }
    }
    const char kvmsg[] = "kvfs-outside-mount\n";
    mkdir("/mntt_m1", 0755);
    mkdir("/homework", 0755);
    int kfd = open("/homework/kv.txt", O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (kfd < 0) return mnt_fail("create /homework/kv.txt");
    if (write(kfd, kvmsg, sizeof(kvmsg) - 1) != (ssize_t)(sizeof(kvmsg) - 1)) {
        close(kfd); return mnt_fail("write kv fs");
    }
    close(kfd);

    if (mount("/dev/null", "/mntt_m1", "ext4", 0, "/mntt_home") != 0) {
        struct stat hs;
        if (stat("/mntt_m1", &hs) == 0 && hs.st_dev == 1) {
            logs("MOUNTTEST: SKIP (mount table disabled)\n");
            return 0;
        }
        return mnt_fail("mount /home");
    }
    struct stat st_home, st_homework, st_root;
    if (stat("/mntt_m1", &st_home) != 0) { umount2("/mntt_m1", 0); return mnt_fail("stat /home"); }
    if (stat("/homework", &st_homework) != 0) { umount2("/mntt_m1", 0); return mnt_fail("stat /homework"); }
    if (stat("/", &st_root) != 0) { umount2("/mntt_m1", 0); return mnt_fail("stat /"); }
    if (st_home.st_dev == st_homework.st_dev) {
        umount2("/mntt_m1", 0);
        logs("MOUNTTEST: SKIP (mount table disabled)\n");
        return 0;
    }
    int rc = 0;
#define MCK(cond, what) do { if (!(cond)) { logs("MOUNTTEST: FAIL " what "\n"); rc = -1; } } while (0)
    MCK(st_home.st_dev != st_homework.st_dev, "st_dev /home vs /homework");
    MCK(st_home.st_dev != st_root.st_dev, "st_dev /home vs /");
    MCK(st_home.st_ino != 0, "st_ino nonzero");
    MCK(S_ISDIR(st_home.st_mode), "/home is a dir");

    // write/read/stat a file through the mount
    const char msg[] = "mounted-write-1234567890";
    int fd = open("/mntt_m1/q.txt", O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (fd < 0) { umount2("/mntt_m1", 0); return mnt_fail("open /home/q.txt"); }
    if (write(fd, msg, sizeof(msg) - 1) != (ssize_t)(sizeof(msg) - 1)) { close(fd); rc = -1; }
    close(fd);
    char rb[128]; memset(rb, 0, sizeof(rb));
    int rn = mnt_read_file("/mntt_m1/q.txt", rb, sizeof(rb));
    MCK(rn == (int)(sizeof(msg) - 1) && memcmp(rb, msg, sizeof(msg) - 1) == 0, "read back /home/q.txt");
    struct stat st_q;
    MCK(stat("/mntt_m1/q.txt", &st_q) == 0, "stat /home/q.txt");
    MCK(st_q.st_dev == st_home.st_dev, "st_dev of /home/q.txt");
    MCK(st_q.st_ino != 0 && st_q.st_ino != st_home.st_ino, "st_ino of /home/q.txt");
    MCK(st_q.st_size == (off_t)(sizeof(msg) - 1), "size of /home/q.txt");

    // the prefix boundary: /homework stays KVFS
    char kb[64]; memset(kb, 0, sizeof(kb));
    int kr = mnt_read_file("/homework/kv.txt", kb, sizeof(kb));
    MCK(kr == (int)(sizeof(kvmsg) - 1) && memcmp(kb, kvmsg, sizeof(kvmsg) - 1) == 0,
        "/homework/kv.txt is KVFS");
    struct stat st_m;
    MCK(stat("/mntt_home/q.txt", &st_m) == 0, "legacy path /mntt_home/q.txt");

    // canonical ".." across the mount boundary
    MCK(mkdir("/mntt_m1/sub", 0755) == 0 || errno == EEXIST, "mkdir /home/sub");
    struct stat st_dd;
    MCK(stat("/mntt_m1/sub/..", &st_dd) == 0 && st_dd.st_dev == st_home.st_dev &&
        st_dd.st_ino == st_home.st_ino, "/mntt_m1/sub/.. == /home");
    MCK(stat("/mntt_m1/..", &st_dd) == 0 && st_dd.st_dev == st_root.st_dev, "/mntt_m1/.. == /");
    MCK(stat("/mntt_m1/sub/../../homework/kv.txt", &st_dd) == 0 &&
        st_dd.st_dev == st_homework.st_dev, ".. across boundary to /homework");

    // chdir / fchdir / getcwd and /proc/self/fd name the full mounted path
    {
        char cw[256]; memset(cw, 0, sizeof(cw));
        int didx = open("/mntt_m1", O_RDONLY | O_DIRECTORY);
        MCK(didx >= 0, "open dir /home");
        MCK(chdir("/mntt_m1") == 0, "chdir /home");
        MCK(getcwd(cw, sizeof(cw)) != 0 && strcmp(cw, "/mntt_m1") == 0, "getcwd /home");
        struct stat fst;
        MCK(fstat(didx, &fst) == 0 && fst.st_dev == st_home.st_dev && fst.st_ino == st_home.st_ino,
            "fstat dir fd dev/ino");
        char fdp[128]; memset(fdp, 0, sizeof(fdp));
        char fdpath[32]; snprintf(fdpath, sizeof(fdpath), "/proc/self/fd/%d", didx);
        ssize_t fl = readlink(fdpath, fdp, sizeof(fdp) - 1);
        MCK(fl > 0 && strcmp(fdp, "/mntt_m1") == 0, "readlink /proc/self/fd/N");
        MCK(chdir("/") == 0, "chdir /");
        if (didx >= 0) {
            MCK(fchdir(didx) == 0, "fchdir dir fd");
            memset(cw, 0, sizeof(cw));
            MCK(getcwd(cw, sizeof(cw)) != 0 && strcmp(cw, "/mntt_m1") == 0, "getcwd after fchdir");
            MCK(chdir("/") == 0, "chdir / again");
            close(didx);
        }
    }

    // chmod/chown/utimens accept on a mounted file (the legacy driver has no
    // setter yet; Ext4Vol SetMeta will store them) and O_TRUNC shrinks a file
    {
        MCK(chmod("/mntt_m1/q.txt", 0640) == 0, "chmod on mount");
        MCK(utimensat(AT_FDCWD, "/mntt_m1/q.txt", 0, 0) == 0, "utimensat on mount");
        int tfd = open("/mntt_m1/q.txt", O_CREAT | O_TRUNC | O_WRONLY, 0644);
        MCK(tfd >= 0, "open O_TRUNC");
        if (tfd >= 0) { MCK(write(tfd, "ab", 2) == 2, "write after O_TRUNC"); close(tfd); }
        struct stat tst;
        MCK(stat("/mntt_m1/q.txt", &tst) == 0 && tst.st_size == 2, "O_TRUNC shrunk to 2");
        // restore for the EXDEV test below (rename needs the file to stay)
        int rfd3 = open("/mntt_m1/q.txt", O_CREAT | O_TRUNC | O_WRONLY, 0644);
        if (rfd3 >= 0) { write(rfd3, msg, sizeof(msg) - 1); close(rfd3); }
    }

    // EXDEV: mount <-> KVFS and mount <-> mount
    errno = 0;
    MCK(rename("/mntt_m1/q.txt", "/homework/moved") == -1 && errno == EXDEV,
        "rename mount->KVFS EXDEV");
    mkdir("/mntt2", 0755);
    int m2 = mount("/dev/null", "/mntt2", "ext4", 0, "/mntt_home2");
    MCK(m2 == 0, "second mount");
    if (m2 == 0) {
        struct stat s2;
        MCK(stat("/mntt2", &s2) == 0 && s2.st_dev != st_root.st_dev, "second mount st_dev");
        errno = 0;
        MCK(rename("/mntt_m1/q.txt", "/mntt2/q2.txt") == -1 && errno == EXDEV,
            "rename cross mounts EXDEV");
        MCK(umount2("/mntt2", 0) == 0, "umount /mntt2");
    }

    // symlink inside the volume with an absolute target outside the mount
    char lk[128]; memset(lk, 0, sizeof(lk));
    ssize_t ln = readlink("/mntt_m1/link_out", lk, sizeof(lk) - 1);
    MCK(ln > 0 && strcmp(lk, "/homework/kv.txt") == 0, "readlink /home/link_out");
    memset(kb, 0, sizeof(kb));
    int lr = mnt_read_file("/mntt_m1/link_out", kb, sizeof(kb));
    MCK(lr == (int)(sizeof(kvmsg) - 1) && memcmp(kb, kvmsg, sizeof(kvmsg) - 1) == 0,
        "open /home/link_out -> KVFS target");
    // create a symlink on the volume through symlink(2) (Ext4Vol::Symlink / facade)
    unlink("/mntt_m1/sym_made");
    if (symlink("/homework/kv.txt", "/mntt_m1/sym_made") != 0) {
        MCK(0, "symlink(2) on mounted volume");
    } else {
        char lk2[128]; memset(lk2, 0, sizeof(lk2));
        ssize_t ln2 = readlink("/mntt_m1/sym_made", lk2, sizeof(lk2) - 1);
        MCK(ln2 > 0 && strcmp(lk2, "/homework/kv.txt") == 0, "readlink sym_made");
        memset(kb, 0, sizeof(kb));
        int lr2 = mnt_read_file("/mntt_m1/sym_made", kb, sizeof(kb));
        MCK(lr2 == (int)(sizeof(kvmsg) - 1) && memcmp(kb, kvmsg, sizeof(kvmsg) - 1) == 0,
            "open sym_made -> KVFS target");
        unlink("/mntt_m1/sym_made");
    }

    // getdents inside the mount and of the parent
    int dfd = open("/mntt_m1", O_RDONLY | O_DIRECTORY);
    int saw_q = 0, saw_sub = 0, saw_link = 0;
    if (dfd >= 0) {
        char dbuf[4096];
        for (;;) {
            long n = syscall(SYS_getdents64, dfd, dbuf, sizeof(dbuf));
            if (n <= 0) break;
            long o = 0;
            while (o < n) {
                struct e4_dirent64* de = (struct e4_dirent64*)(dbuf + o);
                if (de->d_reclen < 20) break;
                if (!strcmp(de->d_name, "q.txt")) saw_q++;
                else if (!strcmp(de->d_name, "sub")) saw_sub++;
                else if (!strcmp(de->d_name, "link_out")) saw_link++;
                o += de->d_reclen;
            }
        }
        close(dfd);
    }
    MCK(saw_q == 1 && saw_sub == 1 && saw_link == 1, "getdents /home (each once)");
    int pfd = open("/", O_RDONLY | O_DIRECTORY);
    int saw_home = 0;
    if (pfd >= 0) {
        char dbuf[4096];
        for (;;) {
            long n = syscall(SYS_getdents64, pfd, dbuf, sizeof(dbuf));
            if (n <= 0) break;
            long o = 0;
            while (o < n) {
                struct e4_dirent64* de = (struct e4_dirent64*)(dbuf + o);
                if (de->d_reclen < 20) break;
                if (!strcmp(de->d_name, "home")) saw_home++;
                o += de->d_reclen;
            }
        }
        close(pfd);
    }
    MCK(saw_home == 1, "getdents / lists home once");

    // statfs of the mount reports ext4; f_bsize must match the volume's real
    // block size (exposed as st_blksize on a mounted file; 1024 on ext4img 256M).
    struct statfs sf; memset(&sf, 0, sizeof(sf));
    if (statfs("/mntt_m1", &sf) == 0) {
        MCK(sf.f_type == 0xEF53, "statfs f_type ext4");
        MCK(sf.f_blocks > 0 && sf.f_bsize > 0 &&
            sf.f_bsize == (unsigned long)st_q.st_blksize,
            "statfs blocks/bsize match volume");
    } else MCK(0, "statfs /mntt_m1");

    // O_APPEND from two processes
    unlink("/mntt_m1/app.log");
    int afds[2];
    afds[0] = open("/mntt_m1/app.log", O_CREAT | O_WRONLY | O_APPEND, 0644);
    afds[1] = open("/mntt_m1/app.log", O_CREAT | O_WRONLY | O_APPEND, 0644);
    const int AN = 200, ARE = 64;
    if (afds[0] >= 0 && afds[1] >= 0) {
        pid_t ch = fork();
        if (ch == 0) {
            char rec[ARE];
            for (int k = 0; k < AN; k++) {
                memset(rec, 'A', ARE); rec[0] = 0x11; rec[ARE - 1] = 0x22;
                if (write(afds[0], rec, ARE) != ARE) _exit(2);
            }
            _exit(0);
        }
        char rec[ARE];
        for (int k = 0; k < AN; k++) {
            memset(rec, 'a', ARE); rec[0] = 0x33; rec[ARE - 1] = 0x44;
            if (write(afds[1], rec, ARE) != ARE) { rc = -1; break; }
        }
        int cst = 0;
        if (ch > 0) waitpid(ch, &cst, 0);
        close(afds[0]); close(afds[1]);
        struct stat ast;
        MCK(stat("/mntt_m1/app.log", &ast) == 0 && ast.st_size == (off_t)(AN * 2 * ARE),
            "append total size");
        int rfd2 = open("/mntt_m1/app.log", O_RDONLY);
        int good = (rfd2 >= 0);
        if (rfd2 >= 0) {
            for (int k = 0; k < AN * 2; k++) {
                ssize_t got = read(rfd2, rec, ARE);
                if (got != ARE) { good = 0; break; }
                int okA = (rec[0] == 0x11 && rec[ARE - 1] == 0x22);
                int okB = (rec[0] == 0x33 && rec[ARE - 1] == 0x44);
                if (!okA && !okB) { good = 0; break; }
            }
            close(rfd2);
        }
        MCK(good, "append records intact");
    } else MCK(0, "append open");
    unlink("/mntt_m1/app.log");

    // 1000-file directory on the volume
    MCK(mkdir("/mntt_m1/bigdir", 0755) == 0 || errno == EEXIST, "mkdir /home/bigdir");
    int big_ok = 1;
    char pth[128];
    for (int i = 0; i < 1000; i++) {
        snprintf(pth, sizeof(pth), "/mntt_m1/bigdir/f%04d", i);
        int f = open(pth, O_CREAT | O_TRUNC | O_WRONLY, 0644);
        if (f < 0) { big_ok = 0; break; }
        if (write(f, "x", 1) != 1) big_ok = 0;
        close(f);
        if (!big_ok) break;
    }
    MCK(big_ok, "create 1000 files");
    int bfd = open("/mntt_m1/bigdir", O_RDONLY | O_DIRECTORY);
    int seen = 0;
    if (bfd >= 0) {
        char dbuf[8192];
        for (;;) {
            long n = syscall(SYS_getdents64, bfd, dbuf, sizeof(dbuf));
            if (n <= 0) break;
            long o = 0;
            while (o < n) {
                struct e4_dirent64* de = (struct e4_dirent64*)(dbuf + o);
                if (de->d_reclen < 20) break;
                if (de->d_name[0] != '.') seen++;
                o += de->d_reclen;
            }
        }
        close(bfd);
    }
    MCK(seen == 1000, "list 1000 files");
    for (int i = 0; i < 1000; i++) {
        snprintf(pth, sizeof(pth), "/mntt_m1/bigdir/f%04d", i);
        unlink(pth);
    }
    rmdir("/mntt_m1/bigdir");

    // O_DIRECTORY on a file and O_EXCL
    errno = 0;
    MCK(open("/mntt_m1/q.txt", O_RDONLY | O_DIRECTORY) == -1 && errno == ENOTDIR,
        "O_DIRECTORY on file -> ENOTDIR");
    errno = 0;
    MCK(open("/mntt_m1/q.txt", O_CREAT | O_EXCL | O_WRONLY, 0644) == -1 && errno == EEXIST,
        "O_EXCL on existing -> EEXIST");

    // lseek return values on a mounted ext4 file + tail/pread after seek
    {
        int lf = open("/mntt_m1/seek.bin", O_CREAT | O_TRUNC | O_RDWR, 0644);
        MCK(lf >= 0, "create seek.bin");
        if (lf >= 0) {
            MCK(write(lf, "0123456789", 10) == 10, "write seek.bin");
            MCK(lseek(lf, 0, SEEK_END) == 10, "lseek SEEK_END returns 10");
            char sb[8]; memset(sb, 0, sizeof(sb));
            MCK(pread(lf, sb, 4, 6) == 4 && memcmp(sb, "6789", 4) == 0,
                "pread after lseek SEEK_END");
            MCK(lseek(lf, 0, SEEK_CUR) == 10, "lseek SEEK_CUR stays 10");
            MCK(lseek(lf, -4, SEEK_END) == 6, "lseek SEEK_END -4 returns 6");
            memset(sb, 0, sizeof(sb));
            MCK(read(lf, sb, 4) == 4 && memcmp(sb, "6789", 4) == 0, "read after SEEK_END -4");
            MCK(lseek(lf, 0, SEEK_CUR) == 10, "lseek SEEK_CUR after read returns 10");
            MCK(lseek(lf, 2, SEEK_SET) == 2, "lseek SEEK_SET 2 returns 2");
            memset(sb, 0, sizeof(sb));
            MCK(read(lf, sb, 2) == 2 && memcmp(sb, "23", 2) == 0, "read after SEEK_SET 2");
            MCK(lseek(lf, 0, SEEK_CUR) == 4, "lseek SEEK_CUR after read2 returns 4");
            // busybox tail -c4 style: seek to end, then pread the last 4 bytes
            off_t end = lseek(lf, 0, SEEK_END);
            MCK(end == 10, "tail: lseek SEEK_END");
            memset(sb, 0, sizeof(sb));
            MCK(pread(lf, sb, 4, end - 4) == 4 && memcmp(sb, "6789", 4) == 0,
                "tail -c4 via pread");
            MCK(lseek(lf, 0, SEEK_CUR) == 10, "pread leaves offset at end");
            close(lf);
        }
        unlink("/mntt_m1/seek.bin");
    }

    // fsync/fdatasync on a mounted file/dir + sync() flush every mounted volume
    {
        int sfd2 = open("/mntt_m1/q.txt", O_RDONLY);
        MCK(sfd2 >= 0, "open q.txt for fsync");
        if (sfd2 >= 0) {
            MCK(fsync(sfd2) == 0, "fsync mounted");
            MCK(fdatasync(sfd2) == 0, "fdatasync mounted");
            MCK(syncfs(sfd2) == 0, "syncfs mounted");
            close(sfd2);
        }
        int dfd2 = open("/mntt_m1", O_RDONLY | O_DIRECTORY);
        MCK(dfd2 >= 0, "open mount dir for fsync");
        if (dfd2 >= 0) {
            MCK(fsync(dfd2) == 0, "fsync mount dir fd");
            MCK(fdatasync(dfd2) == 0, "fdatasync mount dir fd");
            close(dfd2);
        }
        MCK(syscall(SYS_sync) == 0, "sync");
    }

    // msync(MS_SYNC): shared page writeback then commit + flush.  The file is
    // left linked: the mmap page set keeps a hidden fd, and this runner is killed
    // without Ext4MapFlushAll, so unlinking here would orphan its inode on disk.
    {
        int mfd = open("/mntt_m1/msync.bin", O_CREAT | O_TRUNC | O_RDWR, 0644);
        MCK(mfd >= 0 && ftruncate(mfd, 4096) == 0, "msync file create");
        if (mfd >= 0) {
            void* mp = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
            MCK(mp != MAP_FAILED, "mmap shared mount");
            if (mp != MAP_FAILED) {
                memcpy(mp, "msync-ok", 8);
                MCK(msync(mp, 4096, MS_SYNC) == 0, "msync MS_SYNC");
                munmap(mp, 4096);
            }
            close(mfd);
            char msb[8]; memset(msb, 0, sizeof(msb));
            MCK(mnt_read_file("/mntt_m1/msync.bin", msb, sizeof(msb)) == 8 &&
                memcmp(msb, "msync-ok", 8) == 0, "msync persisted");
        }
    }

    // O_CREAT owner/euid and create errno mapping
    {
        unlink("/mntt_m1/owner.bin");
        int ofd = open("/mntt_m1/owner.bin", O_CREAT | O_TRUNC | O_WRONLY, 0644);
        MCK(ofd >= 0, "O_CREAT owner.bin");
        if (ofd >= 0) close(ofd);
        struct stat ost;
        MCK(stat("/mntt_m1/owner.bin", &ost) == 0, "stat owner.bin");
        MCK(ost.st_uid == geteuid() && ost.st_gid == getegid(), "O_CREAT owner euid/egid");
        unlink("/mntt_m1/owner.bin");
        errno = 0;
        MCK(open("/mntt_m1/no_such_dir/x", O_CREAT | O_WRONLY, 0644) == -1 && errno == ENOENT,
            "O_CREAT missing parent ENOENT");
        errno = 0;
        MCK(open("/mntt_m1/q.txt", O_CREAT | O_EXCL | O_WRONLY, 0644) == -1 && errno == EEXIST,
            "O_CREAT|O_EXCL EEXIST");
    }

    // pwrite on an O_APPEND fd appends (Linux behaviour)
    {
        int apf = open("/mntt_m1/apppos.bin", O_CREAT | O_TRUNC | O_RDWR | O_APPEND, 0644);
        MCK(apf >= 0, "open append pwrite file");
        if (apf >= 0) {
            MCK(write(apf, "ab", 2) == 2, "append pwrite initial write");
            MCK(pwrite(apf, "XY", 2, 0) == 2, "pwrite O_APPEND appends");
            MCK(lseek(apf, 0, SEEK_CUR) == 2, "pwrite O_APPEND keeps offset");
            close(apf);
            char apb[8]; memset(apb, 0, sizeof(apb));
            MCK(mnt_read_file("/mntt_m1/apppos.bin", apb, sizeof(apb)) == 4 &&
                memcmp(apb, "abXY", 4) == 0, "pwrite O_APPEND content");
        }
        unlink("/mntt_m1/apppos.bin");
    }

    // directory mtime/ctime updated on create/unlink/rename in the dir
    {
        struct timespec dold[2];
        dold[0].tv_sec = (time_t)1600000000u; dold[0].tv_nsec = 0;
        dold[1].tv_sec = (time_t)1600000000u; dold[1].tv_nsec = 0;
        struct stat dst;
        unlink("/mntt_m1/sub/dts");
        unlink("/mntt_m1/sub/dts2");
        unlink("/mntt_m1/sub/dts3");
        MCK(utimensat(AT_FDCWD, "/mntt_m1/sub", dold, 0) == 0, "dir utimensat old");
        MCK(stat("/mntt_m1/sub", &dst) == 0 && (uint32_t)dst.st_mtime == 1600000000u,
            "dir mtime old");
        int df = open("/mntt_m1/sub/dts", O_CREAT | O_TRUNC | O_WRONLY, 0644);
        if (df >= 0) close(df);
        MCK(df >= 0, "create in subdir for dir mtime");
        MCK(stat("/mntt_m1/sub", &dst) == 0 && (uint32_t)dst.st_mtime > 1600000000u &&
            (uint32_t)dst.st_ctime > 1600000000u, "dir mtime/ctime on create");
        MCK(utimensat(AT_FDCWD, "/mntt_m1/sub", dold, 0) == 0, "dir utimensat old2");
        MCK(unlink("/mntt_m1/sub/dts") == 0, "unlink in subdir");
        MCK(stat("/mntt_m1/sub", &dst) == 0 && (uint32_t)dst.st_mtime > 1600000000u &&
            (uint32_t)dst.st_ctime > 1600000000u, "dir mtime/ctime on unlink");
        int df2 = open("/mntt_m1/sub/dts2", O_CREAT | O_TRUNC | O_WRONLY, 0644);
        if (df2 >= 0) close(df2);
        MCK(utimensat(AT_FDCWD, "/mntt_m1/sub", dold, 0) == 0, "dir utimensat old3");
        MCK(rename("/mntt_m1/sub/dts2", "/mntt_m1/sub/dts3") == 0, "rename in subdir");
        MCK(stat("/mntt_m1/sub", &dst) == 0 && (uint32_t)dst.st_mtime > 1600000000u &&
            (uint32_t)dst.st_ctime > 1600000000u, "dir mtime/ctime on rename");
        unlink("/mntt_m1/sub/dts3");
    }

    // metadata through Ext4Vol::SetMeta: chmod/fchmod, chown/fchown, utimensat/futimens
    {
        const uint32_t T_A = 1700000000u, T_M = 1700000123u;
        const uint32_t T_A2 = 1700000300u, T_M2 = 1700000400u;
        struct timespec ts[2];
        ts[0].tv_sec = (time_t)T_A2; ts[0].tv_nsec = 0;
        ts[1].tv_sec = (time_t)T_M2; ts[1].tv_nsec = 0;
        MCK(chmod("/mntt_m1/q.txt", 0600) == 0, "chmod mounted");
        struct stat ms;
        MCK(stat("/mntt_m1/q.txt", &ms) == 0 && (ms.st_mode & 07777) == 0600, "chmod visible in stat");
        int mf = open("/mntt_m1/q.txt", O_RDONLY);
        MCK(mf >= 0, "open for fchmod/fchown/futimens");
        if (mf >= 0) {
            MCK(fchmod(mf, 0640) == 0, "fchmod mounted");
            MCK(fchown(mf, 1234, 5678) == 0, "fchown mounted");
            MCK(futimens(mf, ts) == 0, "futimens mounted");
            close(mf);
        }
        MCK(stat("/mntt_m1/q.txt", &ms) == 0, "stat after fchmod/fchown/futimens");
        MCK((ms.st_mode & 07777) == 0640, "fchmod stored");
        MCK(ms.st_uid == 1234 && ms.st_gid == 5678, "fchown stored");
        MCK((uint32_t)ms.st_atime == T_A2 && (uint32_t)ms.st_mtime == T_M2, "futimens stored");
        MCK(lchown("/mntt_m1/q.txt", 111, 222) == 0, "lchown mounted");
        MCK(stat("/mntt_m1/q.txt", &ms) == 0 && ms.st_uid == 111 && ms.st_gid == 222, "lchown stored");
        MCK(chown("/mntt_m1/q.txt", 4321, 8765) == 0, "chown mounted");
        struct timespec ts2[2];
        ts2[0].tv_sec = (time_t)T_A; ts2[0].tv_nsec = 0;
        ts2[1].tv_sec = (time_t)T_M; ts2[1].tv_nsec = 0;
        MCK(utimensat(AT_FDCWD, "/mntt_m1/q.txt", ts2, 0) == 0, "utimensat mounted");
        MCK(stat("/mntt_m1/q.txt", &ms) == 0, "stat after chown/utimensat");
        MCK(ms.st_uid == 4321 && ms.st_gid == 8765, "chown stored");
        MCK((uint32_t)ms.st_atime == T_A && (uint32_t)ms.st_mtime == T_M, "utimensat stored");
    }

    // truncate(path) and ftruncate(fd): grow zero-fills, shrink cuts
    {
        int tf = open("/mntt_m1/trunc.bin", O_CREAT | O_TRUNC | O_WRONLY, 0644);
        if (tf < 0) MCK(0, "create trunc.bin");
        else { MCK(write(tf, "abcdefghij", 10) == 10, "write trunc.bin"); close(tf); }
        struct stat tsx;
        MCK(truncate("/mntt_m1/trunc.bin", 20) == 0, "truncate grow 20");
        MCK(stat("/mntt_m1/trunc.bin", &tsx) == 0 && tsx.st_size == 20, "size after truncate grow");
        char tb[32]; memset(tb, 0x7f, sizeof(tb));
        int tr = mnt_read_file("/mntt_m1/trunc.bin", tb, sizeof(tb));
        MCK(tr == 20 && memcmp(tb, "abcdefghij", 10) == 0, "truncate grow keeps data");
        int zeros = 1;
        for (int i = 10; i < 20; i++) if (tb[i] != 0) { zeros = 0; break; }
        MCK(zeros, "truncate grow zero-fills tail");
        MCK(truncate("/mntt_m1/trunc.bin", 4) == 0, "truncate shrink 4");
        memset(tb, 0, sizeof(tb));
        tr = mnt_read_file("/mntt_m1/trunc.bin", tb, sizeof(tb));
        MCK(tr == 4 && memcmp(tb, "abcd", 4) == 0, "truncate shrink content");
        int ffd = open("/mntt_m1/trunc.bin", O_RDWR);
        MCK(ffd >= 0, "open trunc.bin rw");
        if (ffd >= 0) {
            MCK(ftruncate(ffd, 12) == 0, "ftruncate grow 12");
            MCK(pwrite(ffd, "XYZ", 3, 4) == 3, "pwrite after ftruncate");
            close(ffd);
            MCK(stat("/mntt_m1/trunc.bin", &tsx) == 0 && tsx.st_size == 12, "size after ftruncate grow");
            memset(tb, 0, sizeof(tb));
            tr = mnt_read_file("/mntt_m1/trunc.bin", tb, sizeof(tb));
            MCK(tr == 12 && memcmp(tb, "abcdXYZ", 7) == 0, "content after ftruncate grow+pwrite");
            ffd = open("/mntt_m1/trunc.bin", O_RDWR);
            MCK(ffd >= 0 && ftruncate(ffd, 2) == 0, "ftruncate shrink 2");
            if (ffd >= 0) close(ffd);
            memset(tb, 0, sizeof(tb));
            tr = mnt_read_file("/mntt_m1/trunc.bin", tb, sizeof(tb));
            MCK(tr == 2 && memcmp(tb, "ab", 2) == 0, "content after ftruncate shrink");
        }
        unlink("/mntt_m1/trunc.bin");
    }

    // remount: the SetMeta values (mode/owner/mtime) must come back from disk
    MCK(umount2("/mntt_m1", 0) == 0, "umount /home for remount");
    MCK(mount("/dev/null", "/mntt_m1", "ext4", 0, "/mntt_home") == 0, "remount /home");
    {
        struct stat rs;
        MCK(stat("/mntt_m1/q.txt", &rs) == 0, "stat q.txt after remount");
        MCK((rs.st_mode & 07777) == 0640, "remount mode preserved");
        MCK(rs.st_uid == 4321 && rs.st_gid == 8765, "remount uid/gid preserved");
        MCK((uint32_t)rs.st_atime == 1700000000u && (uint32_t)rs.st_mtime == 1700000123u,
            "remount times preserved");
    }

    // unmount: /home is KVFS again
    MCK(umount2("/mntt_m1", 0) == 0, "umount /home");
    struct stat st_after;
    MCK(stat("/mntt_m1", &st_after) == 0 && st_after.st_dev == 1, "after umount /home is KVFS");
    unlink("/homework/kv.txt");
    rmdir("/homework");
    rmdir("/mntt2");
    rmdir("/mntt_m1");
    if (rc == 0) logs("MOUNTTEST: PASS\n"); else logs("MOUNTTEST: FAIL\n");
    return rc;
#undef MCK
}

// two-volume syscall phase (kurono.mounttest=1, run by src/kernel/mount_runner.cpp):
// the two Ext4Vol volumes are already mounted at /e4d and /mnt2.  Checks st_dev,
// KVFS files made through the kernel API, per-volume writes, EXDEV across the two
// mounts, rename within a mount, per-slot fsync and getdents.
static int twov_fail(const char* what) {
    logs("MOUNT2-USER: FAIL "); logs(what); logs(" errno="); logu((uint64_t)errno); logs("\n");
    return 1;
}
static int two_volume_phase(void) {
#define MCK(cond, what) do { if (!(cond)) return twov_fail(what); } while (0)
    struct stat sa, sb, sr;
    if (stat("/e4d", &sa) != 0) return twov_fail("stat /e4d");
    if (stat("/mnt2", &sb) != 0) return twov_fail("stat /mnt2");
    if (stat("/", &sr) != 0) return twov_fail("stat /");
    if (!S_ISDIR(sa.st_mode) || !S_ISDIR(sb.st_mode)) return twov_fail("mount points not dirs");
    if (sa.st_dev == sb.st_dev) return twov_fail("two volumes share st_dev");
    if (sa.st_dev == sr.st_dev) return twov_fail("volume st_dev equals KVFS");
    logs("[mount2] st_dev A="); logu(sa.st_dev); logs(" B="); logu(sb.st_dev); logs("\n");

    char rb[64];
    memset(rb, 0, sizeof(rb));
    int n = mnt_read_file("/e4d/e4d/cwd_rel.txt", rb, sizeof(rb));
    if (n != 6 || memcmp(rb, "relcwd", 6) != 0) return twov_fail("cwd_rel.txt (KVFS SetCwd)");
    memset(rb, 0, sizeof(rb));
    n = mnt_read_file("/e4d/fdtest.txt", rb, sizeof(rb));
    if (n != 6 || memcmp(rb, "fdpath", 6) != 0) return twov_fail("fdtest.txt (KVFS mount fd)");

    int fa = open("/e4d/v_a.txt", O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (fa < 0) return twov_fail("create /e4d/v_a.txt");
    if (write(fa, "volume-A", 8) != 8) { close(fa); return twov_fail("write /e4d/v_a.txt"); }
    close(fa);
    int fb = open("/mnt2/v_b.txt", O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (fb < 0) return twov_fail("create /mnt2/v_b.txt");
    if (write(fb, "volume-B", 8) != 8) { close(fb); return twov_fail("write /mnt2/v_b.txt"); }
    close(fb);
    memset(rb, 0, sizeof(rb));
    n = mnt_read_file("/e4d/v_a.txt", rb, sizeof(rb));
    if (n != 8 || memcmp(rb, "volume-A", 8) != 0) return twov_fail("read /e4d/v_a.txt");
    memset(rb, 0, sizeof(rb));
    n = mnt_read_file("/mnt2/v_b.txt", rb, sizeof(rb));
    if (n != 8 || memcmp(rb, "volume-B", 8) != 0) return twov_fail("read /mnt2/v_b.txt");
    struct stat tmp;
    if (stat("/e4d/v_b.txt", &tmp) == 0) return twov_fail("v_b visible on volume A");
    if (stat("/mnt2/v_a.txt", &tmp) == 0) return twov_fail("v_a visible on volume B");

    errno = 0;
    if (rename("/e4d/v_a.txt", "/mnt2/moved.txt") != -1 || errno != EXDEV)
        return twov_fail("rename A->B must be EXDEV");
    errno = 0;
    if (rename("/mnt2/v_b.txt", "/e4d/moved.txt") != -1 || errno != EXDEV)
        return twov_fail("rename B->A must be EXDEV");
    if (rename("/e4d/v_a.txt", "/e4d/v_a2.txt") != 0) return twov_fail("rename within A");

    int sf = open("/e4d/v_a2.txt", O_RDWR);
    if (sf < 0) return twov_fail("open fsync A");
    if (write(sf, "x", 1) != 1) { close(sf); return twov_fail("write fsync A"); }
    if (fsync(sf) != 0) { close(sf); return twov_fail("fsync A"); }
    close(sf);
    int sf2 = open("/mnt2/v_b.txt", O_RDWR);
    if (sf2 < 0) return twov_fail("open fsync B");
    if (fsync(sf2) != 0) { close(sf2); return twov_fail("fsync B"); }
    close(sf2);

    int dfd = open("/e4d/e4d", O_RDONLY | O_DIRECTORY);
    if (dfd < 0) return twov_fail("open /e4d/e4d");
    int saw_s0 = 0, saw_s7 = 0;
    char dbuf[4096];
    for (;;) {
        long m = syscall(SYS_getdents64, dfd, dbuf, sizeof(dbuf));
        if (m <= 0) break;
        long o = 0;
        while (o < m) {
            struct e4_dirent64* de = (struct e4_dirent64*)(dbuf + o);
            if (de->d_reclen < 20) break;
            if (!strcmp(de->d_name, "s0")) saw_s0 = 1;
            if (!strcmp(de->d_name, "s7")) saw_s7 = 1;
            o += de->d_reclen;
        }
    }
    close(dfd);
    if (!saw_s0 || !saw_s7) return twov_fail("getdents /e4d/e4d");

    // metadata + truncate on the non-legacy Ext4Vol volume A
    {
        int mf = open("/e4d/m.v", O_CREAT | O_TRUNC | O_RDWR, 0644);
        if (mf < 0) return twov_fail("create /e4d/m.v");
        MCK(write(mf, "meta", 4) == 4, "write /e4d/m.v");
        MCK(lseek(mf, 0, SEEK_END) == 4, "lseek SEEK_END Ext4Vol");
        MCK(lseek(mf, 0, SEEK_CUR) == 4, "lseek SEEK_CUR Ext4Vol");
        char mb0[4]; memset(mb0, 0, sizeof(mb0));
        MCK(pread(mf, mb0, 2, 2) == 2 && memcmp(mb0, "ta", 2) == 0, "pread after lseek Ext4Vol");
        MCK(lseek(mf, 1, SEEK_SET) == 1, "lseek SEEK_SET Ext4Vol");
        MCK(lseek(mf, -2, SEEK_END) == 2, "lseek SEEK_END -2 Ext4Vol");
        MCK(fchmod(mf, 0611) == 0, "fchmod Ext4Vol");
        MCK(fchown(mf, 321, 654) == 0, "fchown Ext4Vol");
        struct timespec mts[2];
        mts[0].tv_sec = (time_t)1700001000u; mts[0].tv_nsec = 0;
        mts[1].tv_sec = (time_t)1700001234u; mts[1].tv_nsec = 0;
        MCK(futimens(mf, mts) == 0, "futimens Ext4Vol");
        MCK(fsync(mf) == 0, "fsync Ext4Vol");
        MCK(fdatasync(mf) == 0, "fdatasync Ext4Vol");
        MCK(syncfs(mf) == 0, "syncfs Ext4Vol");
        close(mf);
        struct stat ms;
        MCK(stat("/e4d/m.v", &ms) == 0, "stat /e4d/m.v");
        MCK((ms.st_mode & 07777) == 0611, "Ext4Vol fchmod stored");
        MCK(ms.st_uid == 321 && ms.st_gid == 654, "Ext4Vol fchown stored");
        MCK((uint32_t)ms.st_atime == 1700001000u && (uint32_t)ms.st_mtime == 1700001234u,
            "Ext4Vol futimens stored");
        MCK(chmod("/e4d/m.v", 0640) == 0, "chmod Ext4Vol");
        MCK(lchown("/e4d/m.v", 135, 246) == 0, "lchown Ext4Vol");
        MCK(utimensat(AT_FDCWD, "/e4d/m.v", mts, 0) == 0, "utimensat Ext4Vol");
        MCK(stat("/e4d/m.v", &ms) == 0 && (ms.st_mode & 07777) == 0640 &&
            ms.st_uid == 135 && ms.st_gid == 246, "Ext4Vol chmod/lchown stored");
        MCK(truncate("/e4d/m.v", 10) == 0, "truncate Ext4Vol grow");
        MCK(stat("/e4d/m.v", &ms) == 0 && ms.st_size == 10, "Ext4Vol truncate grow size");
        char mb[24]; memset(mb, 0x7f, sizeof(mb));
        int mn = mnt_read_file("/e4d/m.v", mb, sizeof(mb));
        MCK(mn == 10 && memcmp(mb, "meta", 4) == 0, "Ext4Vol truncate grow content");
        int mff = open("/e4d/m.v", O_RDWR);
        MCK(mff >= 0 && ftruncate(mff, 2) == 0, "ftruncate Ext4Vol shrink");
        if (mff >= 0) close(mff);
        memset(mb, 0, sizeof(mb));
        mn = mnt_read_file("/e4d/m.v", mb, sizeof(mb));
        MCK(mn == 2 && memcmp(mb, "me", 2) == 0, "Ext4Vol ftruncate shrink content");
        unlink("/e4d/m.v");
    }

    // ring-3 /etc union over the KM_KURONO /etc volume
    {
        struct stat es;
        char ub[64]; memset(ub, 0, sizeof(ub));
        MCK(stat("/etc/passwd", &es) == 0 && es.st_dev == 1, "union: /etc/passwd generated dev");
        int un = mnt_read_file("/etc/passwd", ub, sizeof(ub));
        ub[sizeof(ub) - 1] = 0;
        MCK(un > 0 && strstr(ub, "root:x:") != 0, "union: /etc/passwd generated content");
        MCK(stat("/etc/dataonly.txt", &es) == 0 && es.st_dev != 1, "union: /etc/dataonly.txt on volume");
        memset(ub, 0, sizeof(ub)); un = mnt_read_file("/etc/dataonly.txt", ub, sizeof(ub));
        MCK(un == 10 && memcmp(ub, "DATA-ONLY\n", 10) == 0, "union: dataonly content");
        MCK(stat("/etc/uniondir/gen.txt", &es) == 0 && es.st_dev == 1,
            "union: uniondir/gen.txt generated");
        memset(ub, 0, sizeof(ub)); un = mnt_read_file("/etc/uniondir/gen.txt", ub, sizeof(ub));
        MCK(un == 11 && memcmp(ub, "SYSTEM-GEN\n", 11) == 0, "union: gen.txt system content");
        memset(ub, 0, sizeof(ub)); un = mnt_read_file("/etc/uniondir/data.txt", ub, sizeof(ub));
        MCK(un == 11 && memcmp(ub, "DATA-UNION\n", 11) == 0, "union: data.txt data content");
        int gw = open("/etc/uniondir/gen.txt", O_WRONLY | O_TRUNC);
        MCK(gw >= 0, "union: open generated for write");
        if (gw >= 0) { MCK(write(gw, "NEWGEN\n", 7) == 7, "union: write generated"); close(gw); }
        memset(ub, 0, sizeof(ub)); un = mnt_read_file("/system/etc/uniondir/gen.txt", ub, sizeof(ub));
        MCK(un == 7 && memcmp(ub, "NEWGEN\n", 7) == 0, "union: write stayed in /system/etc");
        memset(ub, 0, sizeof(ub)); un = mnt_read_file("/e4d/etc/uniondir/gen.txt", ub, sizeof(ub));
        MCK(un == 9 && memcmp(ub, "DATA-GEN\n", 9) == 0, "union: data gen.txt untouched");
        MCK(mkdir("/etc/dftest", 0755) == 0, "union: mkdir /etc/dftest");
        int cf = open("/etc/dftest/a.conf", O_CREAT | O_TRUNC | O_WRONLY, 0644);
        MCK(cf >= 0 && write(cf, "a-conf\n", 7) == 7, "union: create /etc/dftest/a.conf");
        if (cf >= 0) close(cf);
        cf = open("/etc/dftest.conf", O_CREAT | O_TRUNC | O_WRONLY, 0644);
        MCK(cf >= 0 && write(cf, "top-conf\n", 9) == 9, "union: create /etc/dftest.conf");
        if (cf >= 0) close(cf);
        memset(ub, 0, sizeof(ub)); un = mnt_read_file("/e4d/etc/dftest/a.conf", ub, sizeof(ub));
        MCK(un == 7 && memcmp(ub, "a-conf\n", 7) == 0, "union: a.conf on data volume");
        memset(ub, 0, sizeof(ub)); un = mnt_read_file("/e4d/etc/dftest.conf", ub, sizeof(ub));
        MCK(un == 9 && memcmp(ub, "top-conf\n", 9) == 0, "union: dftest.conf on data volume");
        memset(ub, 0, sizeof(ub)); un = mnt_read_file("/etc/dftest/a.conf", ub, sizeof(ub));
        MCK(un == 7 && memcmp(ub, "a-conf\n", 7) == 0, "union: readback via /etc/dftest/a.conf");
        int dd = open("/etc", O_RDONLY | O_DIRECTORY);
        MCK(dd >= 0, "union: open /etc dir");
        if (dd >= 0) {
            int c_pass = 0, c_data = 0, c_dftest = 0, c_union = 0;
            char db[4096];
            for (;;) {
                long sn = syscall(SYS_getdents64, dd, db, sizeof(db));
                if (sn <= 0) break;
                long o = 0;
                while (o < sn) {
                    struct e4_dirent64* de = (struct e4_dirent64*)(db + o);
                    if (de->d_reclen < 20) break;
                    if (!strcmp(de->d_name, "passwd")) c_pass++;
                    else if (!strcmp(de->d_name, "dataonly.txt")) c_data++;
                    else if (!strcmp(de->d_name, "dftest")) c_dftest++;
                    else if (!strcmp(de->d_name, "uniondir")) c_union++;
                    o += de->d_reclen;
                }
            }
            close(dd);
            MCK(c_pass == 1 && c_data == 1 && c_dftest == 1 && c_union == 1,
                "union: getdents /etc merged unique");
        }
        dd = open("/etc/uniondir", O_RDONLY | O_DIRECTORY);
        MCK(dd >= 0, "union: open /etc/uniondir dir");
        if (dd >= 0) {
            int c_gen = 0, c_data = 0;
            char db[2048];
            for (;;) {
                long sn = syscall(SYS_getdents64, dd, db, sizeof(db));
                if (sn <= 0) break;
                long o = 0;
                while (o < sn) {
                    struct e4_dirent64* de = (struct e4_dirent64*)(db + o);
                    if (de->d_reclen < 20) break;
                    if (!strcmp(de->d_name, "gen.txt")) c_gen++;
                    else if (!strcmp(de->d_name, "data.txt")) c_data++;
                    o += de->d_reclen;
                }
            }
            close(dd);
            MCK(c_gen == 1 && c_data == 1, "union: getdents /etc/uniondir merged unique");
        }
        MCK(rename("/etc/dftest/a.conf", "/etc/dftest/b.conf") == 0, "union: rename data-only");
        MCK(unlink("/etc/dftest.conf") == 0, "union: unlink data-only dftest.conf");
        MCK(stat("/e4d/etc/dftest.conf", &es) != 0, "union: unlink on data volume");
        memset(ub, 0, sizeof(ub)); un = mnt_read_file("/etc/dftest/b.conf", ub, sizeof(ub));
        MCK(un == 7 && memcmp(ub, "a-conf\n", 7) == 0, "union: rename readback");
    }

    // ring-3 /var union over the KM_KURONO /var volume
    {
        struct stat vs;
        char vb[64]; memset(vb, 0, sizeof(vb));
        MCK(stat("/var/lib", &vs) == 0 && vs.st_dev == 1, "var union: /var/lib generated dev");
        MCK(stat("/var/dataonly.txt", &vs) == 0 && vs.st_dev != 1, "var union: dataonly on volume");
        int vn = mnt_read_file("/var/dataonly.txt", vb, sizeof(vb));
        MCK(vn == 9 && memcmp(vb, "DATA-VAR\n", 9) == 0, "var union: dataonly content");
        MCK(stat("/var/cache/gen.txt", &vs) == 0 && vs.st_dev == 1, "var union: cache/gen.txt generated");
        memset(vb, 0, sizeof(vb)); vn = mnt_read_file("/var/cache/gen.txt", vb, sizeof(vb));
        MCK(vn == 11 && memcmp(vb, "SYSTEM-GEN\n", 11) == 0, "var union: gen.txt generated content");
        memset(vb, 0, sizeof(vb)); vn = mnt_read_file("/var/cache/data.txt", vb, sizeof(vb));
        MCK(vn == 11 && memcmp(vb, "DATA-CACHE\n", 11) == 0, "var union: cache/data.txt data content");
        int gv = open("/var/cache/gen.txt", O_WRONLY | O_TRUNC);
        MCK(gv >= 0, "var union: open generated for write");
        if (gv >= 0) { MCK(write(gv, "NEWCACHE\n", 9) == 9, "var union: write generated"); close(gv); }
        memset(vb, 0, sizeof(vb)); vn = mnt_read_file("/system/var/cache/gen.txt", vb, sizeof(vb));
        MCK(vn == 9 && memcmp(vb, "NEWCACHE\n", 9) == 0, "var union: write stayed in /system/var");
        memset(vb, 0, sizeof(vb)); vn = mnt_read_file("/e4d/var/cache/gen.txt", vb, sizeof(vb));
        MCK(vn == 9 && memcmp(vb, "DATA-GEN\n", 9) == 0, "var union: data cache/gen.txt untouched");
        MCK(mkdir("/var/dftest", 0755) == 0, "var union: mkdir /var/dftest");
        int xf = open("/var/dftest/x.txt", O_CREAT | O_TRUNC | O_WRONLY, 0644);
        MCK(xf >= 0 && write(xf, "var-x\n", 6) == 6, "var union: create /var/dftest/x.txt");
        if (xf >= 0) close(xf);
        memset(vb, 0, sizeof(vb)); vn = mnt_read_file("/e4d/var/dftest/x.txt", vb, sizeof(vb));
        MCK(vn == 6 && memcmp(vb, "var-x\n", 6) == 0, "var union: x.txt on data volume");
        memset(vb, 0, sizeof(vb)); vn = mnt_read_file("/var/dftest/x.txt", vb, sizeof(vb));
        MCK(vn == 6 && memcmp(vb, "var-x\n", 6) == 0, "var union: x.txt readback");
        // create under generated /var/lib: data-side copy-up of the directory
        int lf = open("/var/lib/dftest.txt", O_CREAT | O_TRUNC | O_WRONLY, 0644);
        MCK(lf >= 0 && write(lf, "var-lib\n", 8) == 8, "var union: create /var/lib/dftest.txt");
        if (lf >= 0) close(lf);
        memset(vb, 0, sizeof(vb)); vn = mnt_read_file("/e4d/var/lib/dftest.txt", vb, sizeof(vb));
        MCK(vn == 8 && memcmp(vb, "var-lib\n", 8) == 0, "var union: /var/lib copy-up on volume");
        memset(vb, 0, sizeof(vb)); vn = mnt_read_file("/var/lib/dftest.txt", vb, sizeof(vb));
        MCK(vn == 8 && memcmp(vb, "var-lib\n", 8) == 0, "var union: /var/lib/dftest.txt readback");
        MCK(mkdir("/var/lib/dftestdir", 0755) == 0, "var union: mkdir under generated /var/lib");
        MCK(stat("/e4d/var/lib/dftestdir", &vs) == 0 && S_ISDIR(vs.st_mode),
            "var union: /var/lib/dftestdir on volume");
        int vd = open("/var", O_RDONLY | O_DIRECTORY);
        MCK(vd >= 0, "var union: open /var dir");
        if (vd >= 0) {
            int c_cache = 0, c_lib = 0, c_data = 0, c_dftest = 0;
            char db[4096];
            for (;;) {
                long sn = syscall(SYS_getdents64, vd, db, sizeof(db));
                if (sn <= 0) break;
                long o = 0;
                while (o < sn) {
                    struct e4_dirent64* de = (struct e4_dirent64*)(db + o);
                    if (de->d_reclen < 20) break;
                    if (!strcmp(de->d_name, "cache")) c_cache++;
                    else if (!strcmp(de->d_name, "lib")) c_lib++;
                    else if (!strcmp(de->d_name, "dataonly.txt")) c_data++;
                    else if (!strcmp(de->d_name, "dftest")) c_dftest++;
                    o += de->d_reclen;
                }
            }
            close(vd);
            MCK(c_cache == 1 && c_lib == 1 && c_data == 1 && c_dftest == 1,
                "var union: getdents /var merged unique");
        }
        vd = open("/var/cache", O_RDONLY | O_DIRECTORY);
        MCK(vd >= 0, "var union: open /var/cache dir");
        if (vd >= 0) {
            int c_gen = 0, c_data = 0;
            char db[2048];
            for (;;) {
                long sn = syscall(SYS_getdents64, vd, db, sizeof(db));
                if (sn <= 0) break;
                long o = 0;
                while (o < sn) {
                    struct e4_dirent64* de = (struct e4_dirent64*)(db + o);
                    if (de->d_reclen < 20) break;
                    if (!strcmp(de->d_name, "gen.txt")) c_gen++;
                    else if (!strcmp(de->d_name, "data.txt")) c_data++;
                    o += de->d_reclen;
                }
            }
            close(vd);
            MCK(c_gen == 1 && c_data == 1, "var union: getdents /var/cache merged unique");
        }
        // /var/run and /var/lock stay RAM
        int rf = open("/var/run/varrun.txt", O_CREAT | O_TRUNC | O_WRONLY, 0644);
        MCK(rf >= 0 && write(rf, "ramrun\n", 7) == 7, "var union: create /var/run/varrun.txt");
        if (rf >= 0) close(rf);
        memset(vb, 0, sizeof(vb)); vn = mnt_read_file("/var/run/varrun.txt", vb, sizeof(vb));
        MCK(vn == 7 && memcmp(vb, "ramrun\n", 7) == 0, "var union: /var/run readback");
        MCK(stat("/e4d/var/run/varrun.txt", &vs) != 0, "var union: /var/run not on data volume");
        int lk = open("/var/lock/varlock.txt", O_CREAT | O_TRUNC | O_WRONLY, 0644);
        MCK(lk >= 0 && write(lk, "ramlock\n", 8) == 8, "var union: create /var/lock/varlock.txt");
        if (lk >= 0) close(lk);
        memset(vb, 0, sizeof(vb)); vn = mnt_read_file("/var/lock/varlock.txt", vb, sizeof(vb));
        MCK(vn == 8 && memcmp(vb, "ramlock\n", 8) == 0, "var union: /var/lock readback");
        MCK(stat("/e4d/var/lock/varlock.txt", &vs) != 0, "var union: /var/lock not on data volume");
    }

    int e4dfd = open("/e4d", O_RDONLY | O_DIRECTORY);
    MCK(e4dfd >= 0, "open Ext4Vol dir for fsync");
    if (e4dfd >= 0) {
        MCK(fsync(e4dfd) == 0, "fsync Ext4Vol dir fd");
        MCK(fdatasync(e4dfd) == 0, "fdatasync Ext4Vol dir fd");
        close(e4dfd);
    }
    MCK(syscall(SYS_sync) == 0, "sync two Ext4Vols");

    logs("MOUNT2-USER: PASS\n");
#undef MCK
    return 0;
}

int main(int argc, char** argv) {
    if (argc > 1 && strcmp(argv[1], "twomount") == 0) return two_volume_phase();
    if (argc > 1 && strcmp(argv[1], "bench") == 0) return ubench_main();
    uint64_t secs = 60;
    if (argc > 1 && argv[1][0] >= '0' && argv[1][0] <= '9') {
        secs = 0;
        for (const char* s = argv[1]; *s >= '0' && *s <= '9'; s++) secs = secs * 10 + (uint64_t)(*s - '0');
        if (secs == 0) secs = 60;
    }
    logs("[ext4t] start secs="); logu(secs); logs("\n");
    g_deadline_ms = now_ms() + secs * 1000ull;

    // datafs mount table test before the stress (unmounts itself; a no-op/SKIP
    // under kurono.mounttable=0)
    if (mount_phase() < 0) {
        logs("EXT4TEST: FAIL mount table test\n");
        return 1;
    }

    for (unsigned i = 0; i < NPAT; i++) {
        g_shared_fd[i] = open(g_pat_path[i], O_RDONLY);
        if (g_shared_fd[i] < 0) {
            logs("EXT4TEST: FAIL cannot open "); logs(g_pat_path[i]); logs(" (no ext4 volume?)\n");
            return 1;
        }
        struct stat st;
        if (fstat(g_shared_fd[i], &st) != 0 || (uint64_t)st.st_size != g_pat_size[i]) {
            logs("EXT4TEST: FAIL size of "); logs(g_pat_path[i]); logs(" is "); logu((uint64_t)st.st_size); logs("\n");
            return 1;
        }
    }
    { struct stat ds; if (stat("/e4d", &ds) != 0 || !S_ISDIR(ds.st_mode)) { logs("EXT4TEST: FAIL no /e4d (rebuild the image: ext4img.sh)\n"); return 1; } }
    int wprobe = open(g_w_path[0], O_RDWR);
    if (wprobe < 0) { logs("EXT4TEST: FAIL cannot open writer file\n"); return 1; }
    close(wprobe);

    // single threaded namespace checks, run before any thread starts. Needs /e4d.
    struct stat nsst;
    int ns_enabled = (stat(NSROOT, &nsst) == 0 && S_ISDIR(nsst.st_mode));
    if (ns_enabled) { ns_basic(); if (g_failed) { logs("EXT4TEST: FAIL "); logs(g_reason); logs("\n"); return 1; } }
    else logs("[ext4t] no /e4d on this volume: namespace checks skipped\n");

    // the write directory and the O_APPEND probe, run single threaded.
    int wr_on = 0;
    if (ns_enabled) {
        mkdir(WRDIR, 0755);
        struct stat wst;
        wr_on = stat(WRDIR, &wst) == 0 && S_ISDIR(wst.st_mode);
        if (!wr_on) { logs("EXT4TEST: FAIL cannot make " WRDIR "\n"); return 1; }
        int pr = xa_probe();
        if (pr < 0) { logs("EXT4TEST: FAIL cannot create " WRDIR "/xa.dat\n"); return 1; }
        g_xa_on = pr;
        logs(pr ? "[ext4t] O_APPEND honoured: appender checks on\n" : "[ext4t] O_APPEND not honoured (old kls write path): appender checks skipped\n");
    }

    // the child first: fork while this process is still single-threaded
    pid_t child = fork();
    if (child == 0) _exit(child_main());

    pthread_barrier_init(&g_bar, 0, 2);
    pthread_t th[48];
    int nt = 0;
    #define SPAWN(fn, a) do { if (pthread_create(&th[nt], 0, fn, (void*)(uintptr_t)(a)) == 0) nt++; else fail("pthread_create", (uint64_t)nt, 0); } while (0)
    SPAWN(th_pread, 1);
    SPAWN(th_pread, 2);
    SPAWN(th_fd, 3);
    SPAWN(th_churn, 4);
    SPAWN(th_seq, 0);
    SPAWN(th_seq, 1);
    SPAWN(th_writer, 0);
    SPAWN(th_writer, 1);
    SPAWN(th_wreader, 0);    // file 0, lseek+read
    SPAWN(th_wreader, 2);    // file 0, pread
    SPAWN(th_wreader, 1);    // file 1, lseek+read
    SPAWN(th_wreader, 3);    // file 1, pread
    SPAWN(th_meta, 1);       // stat, access and open on the stable and churn files
    SPAWN(th_meta, 2);
    SPAWN(th_list, 0);       // getdents64 of /e4d against the creator
    SPAWN(th_dirchurn, 0);   // mkdir/rmdir d0..d5 (kls)
    // namespace threads. Skipped when the volume has no /e4d, as on an older image.
    if (ns_enabled) {
        SPAWN(th_ns_churn, 0);
        SPAWN(th_ns_churn, 1);
        SPAWN(th_ns_tree, 0);
        SPAWN(th_ns_tree, 1);
        SPAWN(th_ns_over_w, 0);
        SPAWN(th_ns_over_r, 0);
        SPAWN(th_ns_over_r, 1);
        SPAWN(th_ns_ou_reader, 0);
        SPAWN(th_ns_ou_unlinker, 0);
        // exec of a file on the ext4 volume hangs the kernel on the SATA test volume, with or
        // without the namespace changes. So the exec against rename-over threads only run when
        // /e4d/execon exists. The pin itself is covered by the host harness (PinPath, unlink,
        // rename-over).
        if (access(NSROOT "/execon", F_OK) == 0) {
            SPAWN(th_ns_exec_w, 0);
            SPAWN(th_ns_exec_r, 0);
        }
    }
    int xar_idx = -1;
    if (wr_on) {
        g_xp_fd = open(WRDIR "/xp.dat", O_CREAT | O_RDWR, 0644);
        g_xa_fd = g_xa_on ? open(WRDIR "/xa.dat", O_RDWR | O_APPEND) : -1;
        if (g_xp_fd < 0 || (g_xa_on && g_xa_fd < 0)) fail("x shared open", (uint64_t)errno, 0);
        SPAWN(th_xw, 0);
        for (unsigned k = 0; k < XP_N; k++) SPAWN(th_xp, k);
        if (g_xa_on) {
            for (unsigned k = 0; k < XA_N; k++) SPAWN(th_xa, k);
            xar_idx = nt;
            SPAWN(th_xar, 0);
        }
    }

    uint64_t next = now_ms() + 5000;
    while (!stop()) {
        usleep(200000);
        if (now_ms() >= next) {
            next += 5000;
            logs("[ext4t] pread="); logu(c_pread); logs(" seq="); logu(c_seqchunk);
            logs(" fstat="); logu(c_fstat); logs(" open="); logu(c_open);
            logs(" wrec="); logu(c_wrec); logs(" wread="); logu(c_wread);
            logs(" fails="); logu(c_fail); logs("\n");
        }
    }
    for (int i = 0; i < nt; i++) {
        if (i == xar_idx) { g_xa_done = 1; }   // the appenders before it have all joined
        pthread_join(th[i], 0);
    }
    if (g_xp_fd >= 0) close(g_xp_fd);
    if (g_xa_fd >= 0) close(g_xa_fd);
    // phase markers: a hang here (after the joins, in the single-threaded tails) shows
    // up in the serial log as the last line instead of a silent 60 s timeout.
    if (wr_on && !g_failed && g_xa_on) { logs("[ext4t] xa_verify\n"); xa_verify(); }
    if (wr_on && !g_failed) { logs("[ext4t] x_fill\n"); x_fill(); }

    int cst = 0, child_bad = 0;
    if (child > 0) {
        pid_t w = waitpid(child, &cst, 0);
        if (w != child || !WIFEXITED(cst) || WEXITSTATUS(cst) != 0) child_bad = 1;
    } else child_bad = 1;

    int bad = g_failed || child_bad;
    if (!bad && ns_enabled && (c_ns_create < 5 || c_ns_rename < 5 || c_ns_mkdir < 5 || c_ns_over < 5 || c_ns_openunl < 3)) {
        fail("too little namespace work", c_ns_create, c_ns_openunl);
        bad = 1;
    }
    if (!bad && g_failed) bad = 1;   // xa_verify / x_fill run after the joins
    if (!bad && wr_on && (c_xw < 10 || (c_xwpass < 1 && c_xw < 300) || c_xp < 10 || (c_xppass < 1 && c_xp < 300) || (g_xa_on && (c_xa < 10 || c_xar < 3)))) {
        fail("too little write work", c_xw, c_xp);
        bad = 1;
    }
    if (!bad && (c_pread < 10 || c_seqchunk < 10 || c_wrec < 10 || c_wread < 10 || c_open < 10 || c_fstat < 10 ||
                 c_mstat < 10 || c_mopen < 10 || c_mdir < 3 || c_mcreate < 3 || c_munlink < 3)) {
        fail("too little work", c_pread, c_wrec);
        bad = 1;
    }
    if (child_bad && !g_failed) fail("child process failed", (uint64_t)cst, 0);
    logs("[ext4t] counters pread="); logu(c_pread); logs(" pread_bytes="); logu(c_pread_b);
    logs(" seqchunk="); logu(c_seqchunk); logs(" seqrounds="); logu(c_rounds);
    logs(" fstat="); logu(c_fstat); logs(" lseek="); logu(c_lseek);
    logs(" open="); logu(c_open); logs(" stat="); logu(c_stat);
    logs(" wrec="); logu(c_wrec); logs(" wrap="); logu(c_wrap);
    logs(" wread="); logu(c_wread); logs(" wrec_ok="); logu(c_wrec_ok); logs(" wzero="); logu(c_wzero);
    logs(" mstat="); logu(c_mstat); logs(" macc="); logu(c_macc); logs(" mopen="); logu(c_mopen);
    logs(" mdir="); logu(c_mdir); logs(" mnames="); logu(c_mnames); logs(" mcreate="); logu(c_mcreate);
    logs(" munlink="); logu(c_munlink); logs(" menoent="); logu(c_menoent);
    logs(" ns_create="); logu(c_ns_create); logs(" ns_rename="); logu(c_ns_rename);
    logs(" ns_unlink="); logu(c_ns_unlink); logs(" ns_mkdir="); logu(c_ns_mkdir);
    logs(" ns_rmdir="); logu(c_ns_rmdir); logs(" ns_over="); logu(c_ns_over);
    logs(" ns_openunl="); logu(c_ns_openunl); logs(" ns_trunc="); logu(c_ns_trunc); logs(" ns_exec="); logu(c_ns_exec); logs("\n");
    logs("[ext4t] write counters xw="); logu(c_xw); logs(" xwpass="); logu(c_xwpass);
    logs(" xp="); logu(c_xp); logs(" xppass="); logu(c_xppass); logs(" xa="); logu(c_xa);
    logs(" xar="); logu(c_xar); logs(" append="); logu((uint64_t)g_xa_on);
    logs(" fill_mb="); logu(c_xfill_mb); logs(" enospc="); logu(c_xenospc); logs("\n");
    logs(" fails="); logu(c_fail); logs("\n");
    if (bad || g_failed) {
        logs("EXT4TEST: FAIL "); logs(g_reason); logs("\n");
        return 1;
    }
    logs("EXT4TEST: PASS\n");
    return 0;
}
// end of file.
