// a program inside a linux guest calls the host with addresses and lengths of its own choice. the vmcall instruction
// needs no rights, so any program of the guest can do this; only the page numbers need root.
//   musl-gcc -O1 -static -o guestcall guestcall.c && ./guestcall [keys]        in a guest of a test vm only
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
typedef uint64_t u64;
struct regs { u64 a, c, d, b, s, di; };
static struct regs call(u64 a, u64 c, u64 d, u64 b, u64 s, u64 di) {
    __asm__ volatile("vmcall" : "+a"(a), "+c"(c), "+d"(d), "+b"(b), "+S"(s), "+D"(di) :: "memory", "cc");
    return (struct regs){ a, c, d, b, s, di };
}
enum { PG = 4096, N = 24576 };                          // 96 MB
static unsigned char* mem; static u64* pfn;
static int bad;
static void say(int ok, const char* what, u64 r) { printf("guestcall %s %s (%llx)\n", ok ? "ok" : "BAD", what, (unsigned long long)r); if (!ok) bad++; }
static int find(u64 want) { for (int i = 0; i < N; i++) if (pfn[i] == want) return i; return -1; }

static u64 v9(u64 op, u64 a, u64 b, u64 c, u64 p) { return (uint32_t)call(0x20, op, a, b, c, p).a; }

int main(int c, char** v) {
    setvbuf(stdout, 0, _IONBF, 0);
    if (c > 1 && !strcmp(v[1], "keys")) {               // what is typed into the host while we ask for it
        char got[200]; int n = 0;
        printf("guestcall listening\n");
        for (time_t end = time(0) + 12; time(0) < end;) {
            struct regs r = call(0x13, 0, 0, 0, 0, 0);
            if ((uint32_t)r.a != 0xFFFFFFFFu && r.a > 31 && r.a < 127 && n < 199) got[n++] = (char)r.a;
            struct timespec t = { 0, 1000000 }; nanosleep(&t, 0);
        }
        got[n] = 0;
        printf("guestcall keys [%s]\n", got);
        return 0;
    }
    mem = mmap(0, (size_t)N * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    pfn = calloc(N, 8);
    if (mem == MAP_FAILED || !pfn) { printf("guestcall NOT RUN no memory\n"); return 1; }
    memset(mem, 0xAA, (size_t)N * PG); mlock(mem, (size_t)N * PG);
    int f = open("/proc/self/pagemap", O_RDONLY);
    for (int i = 0; i < N; i++) { u64 e = 0; if (pread(f, &e, 8, ((u64)(uintptr_t)mem / PG + (u64)i) * 8) == 8 && e >> 63) pfn[i] = e & ((1ull << 55) - 1); }
    // two pages that follow each other in the guest and not on the host: the end of a 2 MB piece and the next one
    int a = -1, b = -1, tried = 0;
    for (int i = 0; i < N; i++) {
        if (pfn[i] < 0x200 || (pfn[i] & 511) != 511) continue;
        const int k = find(pfn[i] + 1);
        if (k < 0) continue;
        a = i; b = k;
        unsigned char* pa = mem + (size_t)a * PG; unsigned char* pb = mem + (size_t)b * PG;
        memset(pa, 0xAA, PG); memset(pb, 0xAA, PG);
        struct regs r = call(0x12, 1, 0, 0, 0, pfn[a] * PG + PG - 16);      // the wifi name: 64 bytes from here on
        const int here = pa[PG - 1] == 0, there = pb[0] == 0;
        tried++;
        if (here && !there) { say(0, "wifi name: 48 bytes went to memory that is not the guest's", r.a); break; }
    }
    if (!tried) { printf("guestcall NOT RUN no pair of pages\n"); return 1; }
    if (!bad) say(1, "wifi name", (u64)tried);
    const u64 at = pfn[a] * PG + PG - 64;
    struct regs r = call(0x10, 1, 0, 0x7FFFFFFF, (64ull << 16) | 4, at);     // 4 rows, each 2 GB behind the last
    say((uint32_t)r.a == 0xFFFFFFFFu, "picture from outside of the guest", r.a);
    r = call(0x11, 1, (44100ull << 16) | (16 << 8) | 2, 0, 256u << 20, at);  // 256 MB of sound
    say((uint32_t)r.a == 0xFFFFFFFFu, "sound from outside of the guest", r.a);
    // a name cut at 255 characters may not become ".."
    unsigned char* pg = mem + (size_t)a * PG; const u64 gp = pfn[a] * PG;
    memset(pg, 0, PG);
    if (v9(0, 0, 0, 0, 0) == 0 && v9(1, 0, 0, 0, 0) == 0) {
        int fid = 0, ok = 1, steps = 0;
        for (; steps < 130 && ok; steps++) {
            strcpy((char*)pg, "."); ok = v9(2, (u64)fid, (u64)(fid ^ 3 ? 1 + (fid & 1) : 1), 0, gp) == 0;
            if (ok) fid = 1 + (fid & 1);
            strcpy((char*)pg, "..x");
            if (ok && v9(2, (u64)fid, 5, 0, gp) == 0) { say(0, "share: a cut name led out of the shared folder", (u64)steps); break; }
        }
        if (steps >= 130 || !ok) say(1, "share", (u64)steps);
    }
    printf("guestcall %s\n", bad ? "FAILED" : "PASS");
    return bad;
}
