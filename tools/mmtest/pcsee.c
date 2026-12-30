// pcsee FILE SECS: private mappings of one file share their pages in the kernel; nobody may see
// another's writes, and a changed file must be seen by the next mapping.
// the first part only reads FILE, the last part writes to it: give it a file you can lose.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
static const char* path; static unsigned char* ref; static size_t size, msz; static int fails;
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void bad(const char* w, long x) { if (fails++ < 12) printf("pcsee: %s %ld\n", w, x); }
static unsigned char* map(int prot, int fl, void* at) { int f = open(path, O_RDONLY); unsigned char* p = mmap(at, msz, prot, MAP_PRIVATE | fl, f, 0); close(f); return p; }
static long diff(unsigned char* p) { if (!memcmp(p, ref, size)) { for (size_t i = size; i < msz; i++) if (p[i]) return i; return -1; } for (size_t i = 0; i < size; i++) if (p[i] != ref[i]) return i; return -2; }
static void same(const char* w, unsigned char* p) { long d = diff(p); if (d != -1) bad(w, d); }
static int load(void) { struct stat s; int f = open(path, O_RDONLY); if (f < 0 || fstat(f, &s)) return -1; size = s.st_size; msz = (size + 4095) & ~4095ul; free(ref); ref = malloc(size + 1); size_t n = 0; while (n < size) { ssize_t r = read(f, ref + n, size - n); if (r <= 0) break; n += r; } close(f); return n == size ? 0 : -1; }
static void one(unsigned r) {
    unsigned char* a = map(PROT_READ, 0, 0); if (a == MAP_FAILED) { bad("map", errno); return; } same("read only map", a);
    unsigned char* b = map(PROT_READ | PROT_WRITE, 0, 0); if (b == MAP_FAILED) { bad("map rw", errno); munmap(a, msz); return; } same("writable map", b);
    size_t pg = (r % (msz / 4096)) * 4096; memset(b + pg, r, 4096); if (diff(a) != -1) bad("write to b seen in a", pg);
    if (mprotect(a, msz, PROT_READ | PROT_WRITE)) bad("mprotect", errno);
    a[pg] ^= 0x5a; a[msz - 1] = 7; unsigned char* c = map(PROT_READ, 0, 0); same("write after mprotect seen in a new map", c);
    int z = open("/dev/zero", O_RDONLY); if (read(z, c + pg, 100) != -1 || errno != EFAULT) bad("kernel wrote into a read only page", pg);
    if (read(z, a + pg, 100) != 100) bad("kernel could not write", errno); close(z); same("kernel write seen", c);
    pid_t k = fork(); if (!k) { fails = 0; mprotect(c, msz, 3); memset(c, r + 1, msz < 65536 ? msz : 65536); unsigned char* d = map(PROT_READ, 0, 0); same("own write seen in child's new map", d); _exit(fails ? 1 : 0); }
    int st = 0; waitpid(k, &st, 0); if (st) bad("child", st); same("child's write seen in parent", c);
    // as a loader: the whole file, then parts of it again at the same place, one moved by a page
    size_t h = (msz / 8192) * 4096; int f = open(path, O_RDONLY);
    if (h >= 8192) { mmap(c, h, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_FIXED, f, 0); mmap(c + h, msz - h, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, f, h); same("parts mapped again", c); c[h] ^= 1; c[h] ^= 1;
        mmap(c + 4096, h - 4096, PROT_READ, MAP_PRIVATE | MAP_FIXED, f, 0); if (memcmp(c + 4096, ref, h - 4096)) bad("moved part", 0); }
    close(f); munmap(a, msz); munmap(b, msz); munmap(c, msz);
}
static volatile int stop; static void* loop(void* a) { unsigned r = (unsigned)(long)a; while (!stop) { r = r * 1103515245 + 12345; unsigned char* p = map(r & 0x100000 ? 3 : 1, 0, 0); if (p == MAP_FAILED) { bad("thread map", errno); break; } same("thread", p); if (r & 0x100000) p[(r >> 4) % msz] ^= 9; munmap(p, msz); } return 0; }
// two other programs have the file mapped, each with a page of its own changed, while it is written.
// their bytes are the old ones or the new ones (linux shows the new ones), never something else,
// and their own page stays theirs. a mapping they make afterwards has the new bytes.
static void held(void) {
    int up[2], dn[2][2]; pid_t k[2]; if (pipe(up)) return; char x = 0; const size_t at = size / 3, len = 9000; if (size < 40000) return;
    for (int i = 0; i < 2; i++) { if (pipe(dn[i])) return; if (!(k[i] = fork())) {
        fails = 0; unsigned char* m = map(3, 0, 0); unsigned char* q = map(1, 0, 0); m[100] = 0xa0 + i; if (diff(q) != -1) bad("held: first", 0);
        write(up[1], &x, 1); read(dn[i][0], &x, 1);
        for (size_t o = 0; o < size; o++) { int in = o >= at && o < at + len; if (o != 100 && m[o] != ref[o] && !(in && m[o] == 0xEE)) { bad("held: strange byte", o); break; } if (q[o] != ref[o] && !(in && q[o] == 0xEE)) { bad("held: strange byte ro", o); break; } }
        if (m[100] != 0xa0 + i) bad("held: own page lost", m[100]);
        unsigned char* w = map(1, 0, 0); for (size_t o = at; o < at + len; o++) if (w[o] != 0xEE) { bad("held: new map is old", o); break; } if (w[100] != ref[100]) bad("held: private write in the file", w[100]);
        _exit(fails ? 1 : 0); } }
    read(up[0], &x, 1); read(up[0], &x, 1); int f = open(path, O_RDWR); unsigned char b[9000]; memset(b, 0xEE, len); if (pwrite(f, b, len, at) != (long)len) bad("held: pwrite", errno); close(f);
    for (int i = 0; i < 2; i++) write(dn[i][1], &x, 1); for (int i = 0; i < 2; i++) { int st; waitpid(k[i], &st, 0); if (st) bad("held: program failed", i); }
    load(); printf("pcsee: written while two programs had it mapped, fails=%d\n", fails);
}
static void gone(void) {   // unlinked while mapped: the mapping keeps its bytes
    unsigned char* m = map(1, 0, 0); unsigned char* w = map(3, 0, 0); if (unlink(path)) bad("unlink", errno); same("mapped, file gone", m); w[5] = 1; w[5] = ref[5]; same("mapped rw, file gone", w);
    int f = open(path, O_CREAT | O_RDWR, 0755); write(f, "new", 3); close(f); same("mapped, another file with the name", m); struct stat t; stat(path, &t); if (t.st_size != 3) bad("new file size", t.st_size); munmap(m, msz); munmap(w, msz);
}
int main(int c, char** v) {
    if (c > 3 && !strcmp(v[1], "hog")) {   // hog MB ROUNDS: takes memory and gives it back
        size_t z = (size_t)atoi(v[2]) << 20; for (int i = 0; i < atoi(v[3]); i++) { char* p = mmap(0, z, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); if (p == MAP_FAILED) break; for (size_t o = 0; o < z; o += 4096) p[o] = 1; usleep(300000); munmap(p, z); usleep(300000); } return 0; }
    if (c > 2 && !strcmp(v[1], "ro")) {    // ro FILE...: every file mapped and compared
        long mb = 0; for (int r = 0; r < 3; r++) for (int i = 2; i < c; i++) { path = v[i]; if (load() || !size) continue; unsigned char* p = map(PROT_READ, 0, 0); if (p == MAP_FAILED) { bad("ro map", errno); continue; } same(path, p); munmap(p, msz); mb += size >> 20; }
        printf("pcsee ro files=%d mb=%ld fails=%d %s\n", c - 2, mb, fails, fails ? "FAIL" : "PASS"); return 0; }
    path = v[1]; double secs = c > 2 ? atof(v[2]) : 3; if (load()) { printf("pcsee: no file %s FAIL\n", path); return 1; }
    double end = now() + secs; long n = 0; pid_t k[4]; setvbuf(stdout, 0, _IOLBF, 0);
    for (int i = 0; i < 4; i++) if (!(k[i] = fork())) { pthread_t t[2]; for (long q = 0; q < 2; q++) pthread_create(&t[q], 0, loop, (void*)(i * 10 + q + 1)); unsigned r = i * 977 + 3; while (now() < end) { r = r * 1103515245 + 12345; one(r >> 8); n++; } stop = 1; pthread_join(t[0], 0); pthread_join(t[1], 0); if (i == 0) printf("pcsee: rounds of one process %ld\n", n); _exit(fails ? 1 : 0); }
    int badp = 0; for (int i = 0; i < 4; i++) { int st; waitpid(k[i], &st, 0); if (st) badp++; } if (badp) bad("processes that failed", badp);
    // the file changes: a map made before keeps working, one made after sees the new bytes
    int ro = access(path, W_OK); long wr = 0;
    if (!ro) held();
    if (!ro) for (int i = 0; i < 20; i++) {
        unsigned char* o = map(PROT_READ, 0, 0); int f = open(path, O_RDWR); if (f < 0) break;
        unsigned char m[5000]; memset(m, 0x30 + i, sizeof m); size_t at = (i * 7919) % (size > 6000 ? size - 5000 : 1); if (pwrite(f, m, sizeof m, at) != sizeof m) bad("pwrite", errno); close(f);
        if (load()) bad("load", 0); if (memcmp(ref + at, m, size - at < sizeof m ? size - at : sizeof m)) bad("read after write", at);
        unsigned char* w = map(PROT_READ, 0, 0); same("map after a write", w); munmap(w, msz); munmap(o, msz);
        if (i == 10) { truncate(path, size / 2 + 77); if (load()) bad("load2", 0); w = map(PROT_READ, 0, 0); same("map after truncate", w); munmap(w, msz); }
        if (i == 15) { char tmp[300]; snprintf(tmp, sizeof tmp, "%s.new", path); f = open(tmp, O_CREAT | O_TRUNC | O_RDWR, 0755); for (int q = 0; q < 40; q++) if (write(f, m, sizeof m) < 0) bad("write new", errno); close(f); rename(tmp, path); if (load()) bad("load3", 0); w = map(PROT_READ, 0, 0); if (size != 200000) bad("size after rename", size); same("map after rename", w); munmap(w, msz); }
        wr++;
    }
    if (!ro) gone();
    printf("pcsee %s size=%zu writes=%ld fails=%d %s\n", path, size, wr, fails, fails ? "FAIL" : "PASS"); return 0;
}
