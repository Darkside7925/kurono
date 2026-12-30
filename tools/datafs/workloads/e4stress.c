// e4stress.c - file work with a model, for the data volume (stress.sh builds it static with musl).
//   e4stress run DIR SEED OPS PROCS   PROCS workers, each with its own tree under DIR; every worker
//                                     knows what each of its files must hold and checks as it goes
//   e4stress verify DIR PROCS         compare every tree with the model the worker left (DIR/m<k>)
//   e4stress full DIR                 fill the volume: only ENOSPC is allowed, nothing old may change,
//                                     and after deleting everything works again
//   e4stress inodes DIR               the same with files until the inodes are gone
//   e4stress big FILE GB | bigck FILE GB   a file past 2 and 4 GB, written and read back
// output lines start with "e4s". exit 0 = all right.
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define NF 160
#define MAXSZ (3u << 20)
typedef struct { char p[200]; int kind; uint32_t size; uint8_t* d; int same; } F;   // kind 0 none 1 file 2 symlink; same: hard link of
static F f[NF];
static uint64_t rs;
static int bad, nospc;
static char base[128];
static uint32_t rnd(uint32_t n) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return n ? (uint32_t)((rs >> 11) % n) : 0; }
static void say(const char* what, const char* p) { printf("e4s FAIL %s %s: %s\n", what, p, strerror(errno)); fflush(stdout); bad++; }
static int soft(void) { if (errno == ENOSPC) { nospc++; return 1; } return 0; }
static void fill(uint8_t* d, uint32_t n) { uint32_t v = rnd(1u << 30); for (uint32_t i = 0; i < n; i++) d[i] = (uint8_t)(v + i * 7 + (i >> 9)); }
static uint64_t hash(const uint8_t* d, uint32_t n) { uint64_t h = 1469598103934665603ull; for (uint32_t i = 0; i < n; i++) { h ^= d[i]; h *= 1099511628211ull; } return h; }
static int rdall(const char* p, uint8_t* b, uint32_t cap) {
    int fd = open(p, O_RDONLY); if (fd < 0) return -1;
    uint32_t o = 0; int k;
    while (o < cap && (k = read(fd, b + o, cap - o)) > 0) o += k;
    struct stat st; int r = fstat(fd, &st); close(fd);
    return r || k < 0 || st.st_size != o ? -2 : (int)o;
}
static uint8_t tmp[MAXSZ + 65536];
static void check(F* x) {
    if (x->kind == 2) { char t[200]; int n = readlink(x->p, t, sizeof t - 1); if (n < 0) { say("readlink", x->p); return; } t[n] = 0; if (strcmp(t, (char*)x->d)) say("link target", x->p); return; }
    int n = rdall(x->p, tmp, sizeof tmp);
    if (n != (int)x->size) { printf("e4s FAIL size %s %d want %u\n", x->p, n, x->size); bad++; return; }
    if (memcmp(tmp, x->d, x->size)) { uint32_t i = 0; while (tmp[i] == x->d[i]) i++; printf("e4s FAIL bytes %s at %u of %u\n", x->p, i, x->size); bad++; }
}
static void each_same(F* x) { for (int i = 0; i < NF; i++) if (f[i].kind == 1 && f[i].d == x->d) f[i].size = x->size; }
static void newname(char* o, int w) {
    char d[80]; snprintf(d, sizeof d, "%s/w%d/d%u", base, w, rnd(6)); mkdir(d, 0755);
    snprintf(o, 200, "%s/%s%u", d, rnd(5) ? "f" : "a_long_name_that_fills_the_directory_blocks_faster_than_a_short_one_", rnd(100000));
}
static void one(int w) {
    F* x = &f[rnd(NF)]; uint32_t k = rnd(100);
    if (!x->kind) {
        char p[200]; newname(p, w); struct stat st; if (!lstat(p, &st)) return;
        if (k < 6) { char t[60]; snprintf(t, sizeof t, "target/%u", rnd(1000)); if (symlink(t, p)) { if (!soft()) say("symlink", p); return; } strcpy(x->p, p); x->kind = 2; x->d = (uint8_t*)strdup(t); x->same = 0; return; }
        if (k < 16) { F* y = &f[rnd(NF)]; if (y->kind != 1) return; if (link(y->p, p)) { static int once; if (errno == EPERM || errno == EMLINK || errno == ENOSYS || errno == EOPNOTSUPP) { if (!once++ && !w) printf("e4s note link(): %s\n", strerror(errno)); } else if (!soft()) say("link", p); return; } strcpy(x->p, p); x->kind = 1; x->d = y->d; x->size = y->size; x->same = 1; return; }
        int fd = open(p, O_CREAT | O_EXCL | O_RDWR, 0644); if (fd < 0) { if (!soft()) say("create", p); return; }
        x->d = calloc(1, MAXSZ + 65536); strcpy(x->p, p); x->kind = 1; x->same = 0;
        uint32_t n = rnd(4) ? rnd(20000) : rnd(400000), o = 0; fill(x->d, n);
        while (o < n) { int c = 1 + rnd(70000); if (c > (int)(n - o)) c = n - o; int r = write(fd, x->d + o, c); if (r <= 0) { if (!soft()) say("write", p); break; } o += r; }
        memset(x->d + o, 0, n - o); x->size = o; close(fd); return;
    }
    if (x->kind == 2) { if (k < 40) { if (unlink(x->p)) say("unlink", x->p); free(x->d); x->kind = 0; x->d = 0; } else check(x); return; }
    if (k < 14) {   // unlink, sometimes while it is open and read afterwards
        int fd = rnd(3) ? -1 : open(x->p, O_RDONLY); if (unlink(x->p)) say("unlink", x->p);
        if (fd >= 0) { uint32_t o = 0; int r; while (o < sizeof tmp && (r = read(fd, tmp + o, 65536 < sizeof tmp - o ? 65536 : sizeof tmp - o)) > 0) o += r; if (o != x->size || memcmp(tmp, x->d, o)) say("read after unlink", x->p); close(fd); }
        int used = 0; for (int i = 0; i < NF; i++) if (&f[i] != x && f[i].kind == 1 && f[i].d == x->d) used = 1;
        if (!used) free(x->d); x->kind = 0; x->d = 0; return;
    }
    if (k < 26) {   // rename, sometimes over another file
        char p[200]; F* y = &f[rnd(NF)];
        if (rnd(2) && y->kind == 1 && y != x && y->d != x->d) { if (rename(x->p, y->p)) { if (!soft()) say("rename over", y->p); return; }
            int used = 0; for (int i = 0; i < NF; i++) if (&f[i] != y && f[i].kind == 1 && f[i].d == y->d) used = 1;
            strcpy(x->p, y->p); if (!used) free(y->d); y->kind = 0; y->d = 0; return; }
        newname(p, w); struct stat st; if (!lstat(p, &st)) return; if (rename(x->p, p)) { if (!soft()) say("rename", p); return; } strcpy(x->p, p); return;
    }
    int fd = open(x->p, O_RDWR); if (fd < 0) { say("open", x->p); return; }
    if (k < 50) {   // overwrite, append, or leave a hole
        uint32_t o = rnd(5) ? rnd(x->size + 1) : x->size + rnd(300000), n = 1 + rnd(rnd(3) ? 9000 : 120000); if (o + n > MAXSZ) { close(fd); return; }
        uint8_t* b = malloc(n); fill(b, n); int r = pwrite(fd, b, n, o); if (r <= 0) { if (!soft()) say("pwrite", x->p); } else { memcpy(x->d + o, b, r); if (o + r > x->size) x->size = o + r; each_same(x); } free(b);
    } else if (k < 62) { uint32_t n = rnd(2) ? rnd(x->size + 1) : x->size + rnd(200000); if (n <= MAXSZ) { if (ftruncate(fd, n)) { if (!soft()) say("ftruncate", x->p); } else { if (n < x->size) memset(x->d + n, 0, x->size - n); x->size = n; each_same(x); } } }
    else if (k < 78 && x->size) {   // shared mapping
        uint8_t* m = mmap(0, x->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0); if (m == MAP_FAILED) say("mmap", x->p);
        else { for (int j = rnd(6) + 1; j; j--) { uint32_t o = rnd(x->size), n = 1 + rnd(3000); if (o + n > x->size) n = x->size - o; if (rnd(8)) { fill(tmp, n); memcpy(m + o, tmp, n); memcpy(x->d + o, tmp, n); } else if (memcmp(m + o, x->d + o, n)) say("mapped bytes", x->p); }
            if (rnd(2) && msync(m, x->size, MS_SYNC) && !soft()) say("msync", x->p); munmap(m, x->size); }
    } else if (k < 84) { if (fsync(fd)) say("fsync", x->p); }
    close(fd); if (k >= 84) check(x);
}
static int worker(int w, uint64_t seed, int ops) {
    char p[200]; rs = seed * 7919 + w * 104729 + 1; for (int i = 0; i < 8; i++) rnd(1);
    snprintf(p, sizeof p, "%s/w%d", base, w); mkdir(p, 0755);
    for (int i = 0; i < ops && bad < 20; i++) one(w);
    for (int i = 0; i < NF; i++) if (f[i].kind) check(&f[i]);
    snprintf(p, sizeof p, "%s/m%d", base, w); FILE* o = fopen(p, "w"); int n = 0; if (!o) { say("model", p); return 1; }
    for (int i = 0; i < NF; i++) if (f[i].kind) { n++; fprintf(o, "%d %u %llx %s\n", f[i].kind, f[i].size, (unsigned long long)(f[i].kind == 2 ? hash(f[i].d, strlen((char*)f[i].d)) : hash(f[i].d, f[i].size)), f[i].p + strlen(base)); }
    if (fflush(o) || fsync(fileno(o)) || fclose(o)) say("model write", p);
    printf("e4s worker %d files=%d nospace=%d bad=%d\n", w, n, nospc, bad); fflush(stdout); return bad ? 1 : 0;
}
static int count(const char* d) { int n = 0; DIR* q = opendir(d); struct dirent* e; if (!q) return 0; while ((e = readdir(q))) { if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue; char p[512]; struct stat st; snprintf(p, sizeof p, "%s/%s", d, e->d_name); if (!lstat(p, &st) && S_ISDIR(st.st_mode)) n += count(p); else n++; } closedir(q); return n; }
static int verify(int procs) {
    int tot = 0;
    for (int w = 0; w < procs; w++) {
        char p[400], rel[200]; snprintf(p, sizeof p, "%s/m%d", base, w); FILE* i = fopen(p, "r"); if (!i) { say("no model", p); continue; }
        int kind, n = 0; unsigned size; unsigned long long h;
        while (fscanf(i, "%d %u %llx %199s", &kind, &size, &h, rel) == 4) { n++; snprintf(p, sizeof p, "%s%s", base, rel); uint64_t g; int k;
            if (kind == 2) { k = readlink(p, (char*)tmp, 1000); if (k < 0) { say("readlink", p); continue; } g = hash(tmp, k); }
            else { k = rdall(p, tmp, sizeof tmp); if (k != (int)size) { printf("e4s FAIL size %s %d want %u\n", p, k, size); bad++; continue; } g = hash(tmp, k); }
            if (g != h) { printf("e4s FAIL bytes %s\n", p); bad++; } }
        fclose(i); snprintf(p, sizeof p, "%s/w%d", base, w); int c = count(p); if (c != n) { printf("e4s FAIL %s has %d names, want %d\n", p, c, n); bad++; } tot += n; }
    printf("e4s VERIFY files=%d bad=%d\n", tot, bad); return bad ? 1 : 0;
}
static int full(int ino) {
    char p[300], q[300]; static uint8_t b[1 << 20]; struct stat st; long n = 0, made = 0; int e = 0;
    snprintf(p, sizeof p, "%s/keep", base); int k = open(p, O_CREAT | O_TRUNC | O_RDWR, 0644); rs = 99; fill(b, 300000); if (k < 0 || write(k, b, 300000) != 300000 || fsync(k)) say("keep", p); uint64_t kh = hash(b, 300000);
    for (int i = 0; !e && i < 4000000; i++) {
        if (ino && i % 2000 == 0) { snprintf(q, sizeof q, "%s/i%d", base, i / 2000); if (mkdir(q, 0755)) { e = errno; break; } }
        if (ino) snprintf(q, sizeof q, "%s/i%d/%d", base, i / 2000, i); else snprintf(q, sizeof q, "%s/fill%d", base, i);
        int fd = open(q, O_CREAT | O_EXCL | O_WRONLY, 0644); if (fd < 0) { e = errno; break; } made++;
        if (!ino) for (int j = 0; j < 64; j++) { int r = write(fd, b, sizeof b); if (r < 0) { e = errno; break; } n += r; if (r < (int)sizeof b) { r = write(fd, b + r, sizeof b - r); if (r < 0) { e = errno; break; } n += r; } }
        if (close(fd) && !e) e = errno;
    }
    printf("e4s full after %ld files, %ld KB: %s\n", made, n >> 10, strerror(e)); if (e != ENOSPC) { bad++; printf("e4s FAIL want ENOSPC\n"); }
    int x[6] = {0}; snprintf(q, sizeof q, "%s/one", base); int fd = open(q, O_CREAT | O_WRONLY, 0644); if (fd < 0) x[0] = errno; else { for (int i = 0; i < 80; i++) if (write(fd, b, 65536) < 0) { x[0] = errno; break; } if (fsync(fd)) x[1] = errno; close(fd); }
    snprintf(q, sizeof q, "%s/dir", base); for (int i = 0; i < 9 && !x[2]; i++) { snprintf(q, sizeof q, "%s/dir%d", base, i); if (mkdir(q, 0755)) x[2] = errno; }
    snprintf(q, sizeof q, "%s/keep2", base); if (rename(p, q)) x[3] = errno; else if (rename(q, p)) say("rename back", q);
    snprintf(q, sizeof q, "%s/sym", base); if (symlink("a/b", q)) x[4] = errno;
    printf("e4s when full: write/create %d fsync %d mkdir %d rename %d symlink %d (0 or 28)\n", x[0], x[1], x[2], x[3], x[4]); for (int i = 0; i < 5; i++) if (x[i] && x[i] != ENOSPC) { bad++; printf("e4s FAIL wrong error %d\n", x[i]); } if (x[1]) { bad++; printf("e4s FAIL fsync of what was accepted\n"); }
    if (rdall(p, tmp, sizeof tmp) != 300000 || hash(tmp, 300000) != kh) say("keep changed", p);
    for (long i = 0; i < made; i++) { if (ino) snprintf(q, sizeof q, "%s/i%ld/%ld", base, i / 2000, i); else snprintf(q, sizeof q, "%s/fill%ld", base, i); if (unlink(q)) { say("unlink", q); break; } if (ino && (i % 2000 == 1999 || i == made - 1)) { snprintf(q, sizeof q, "%s/i%ld", base, i / 2000); if (rmdir(q)) say("rmdir", q); } }
    sync(); long again = 0; for (int i = 0; i < 200; i++) { snprintf(q, sizeof q, "%s/again%d", base, i); fd = open(q, O_CREAT | O_WRONLY, 0644); if (fd < 0 || write(fd, b, 100000) != 100000) { say("after deleting", q); break; } again++; close(fd); }
    if (stat(p, &st) || st.st_size != 300000) say("keep", p); printf("e4s FULL files=%ld again=%ld bad=%d\n", made, again, bad); return bad ? 1 : 0;
}
static int big(const char* p, int gb, int ck) {
    static uint64_t b[1 << 17]; int fd = open(p, ck ? O_RDONLY : O_CREAT | O_TRUNC | O_RDWR, 0644); if (fd < 0) { say("open", p); return 1; }
    uint64_t n = (uint64_t)gb << 10;
    for (int pass = ck; pass < 2; pass++) for (uint64_t i = 0; i < n && bad < 5; i++) { if (i * 8 > n * 7 && i % 3) continue;   // the last part has holes
        if (!pass) { for (uint32_t j = 0; j < 1 << 17; j++) b[j] = i * 1000003 + j; for (uint32_t o = 0; o < sizeof b; ) { ssize_t r = pwrite(fd, (char*)b + o, sizeof b - o, (off_t)(i << 20) + o); if (r <= 0) { say("pwrite", p); break; } o += r; } }
        else { for (uint32_t o = 0; o < sizeof b; ) { ssize_t r = pread(fd, (char*)b + o, sizeof b - o, (off_t)(i << 20) + o); if (r <= 0) { say("pread", p); break; } o += r; } for (uint32_t j = 0; j < 1 << 17; j++) if (b[j] != i * 1000003 + j) { printf("e4s FAIL big at MB %llu word %u\n", (unsigned long long)i, j); bad++; break; } } if (!pass && i == n - 1 && fsync(fd)) say("fsync", p); }
    struct stat st; fstat(fd, &st); printf("e4s BIG%s size=%lld blocks=%lld bad=%d\n", ck ? "CK" : "", (long long)st.st_size, (long long)st.st_blocks, bad); close(fd); return bad ? 1 : 0;
}
int main(int c, char** v) {
    if (c < 3) return 2;
    snprintf(base, sizeof base, "%s", v[2]);
    if (!strcmp(v[1], "big") || !strcmp(v[1], "bigck")) return big(v[2], atoi(v[3]), v[1][3] == 'c');
    if (!strcmp(v[1], "verify")) return verify(atoi(v[3]));
    mkdir(base, 0755);
    if (!strcmp(v[1], "full")) return full(0);
    if (!strcmp(v[1], "inodes")) return full(1);
    int procs = atoi(v[5]), rc = 0;
    for (int w = 0; w < procs; w++) if (!fork()) _exit(worker(w, strtoull(v[3], 0, 10), atoi(v[4])));
    for (int s, w = 0; w < procs; w++) { if (wait(&s) < 0) { printf("e4s FAIL wait\n"); rc = 1; } else if (s) { rc = 1; printf("e4s FAIL worker status %x\n", s); } }
    sync(); printf("e4s RUN rc=%d\n", rc); return rc;
}
