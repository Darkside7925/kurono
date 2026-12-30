// mapfix: what mmap(MAP_FIXED) over a reservation leaves behind, the pattern of allocators (scudo
// commits and gives back memory this way). runs the same on linux and on kurono.
#define _GNU_SOURCE
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define PG 4096UL
static sigjmp_buf jb;
static int bad;
static void onsegv(int s) { (void)s; siglongjmp(jb, 1); }
static int faults(volatile char *p, int write)
{
    if (sigsetjmp(jb, 1)) return 1;
    if (write) *p = 1; else (void)*p;
    return 0;
}
static void check(const char *what, int ok)
{
    printf("mapfix %s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) bad++;
}
static char *reserve(int prot, int extra)
{
    return mmap(0, 64 * PG, prot, MAP_PRIVATE | MAP_ANONYMOUS | extra, -1, 0);
}
static char *over(char *at, int pages, int prot)
{
    return mmap(at, pages * PG, prot, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
}

int main(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = onsegv;
    sigaction(SIGSEGV, &sa, 0);
    setvbuf(stdout, 0, _IOLBF, 0);

    char *r = reserve(PROT_NONE, MAP_NORESERVE), *m = over(r + 4 * PG, 16, PROT_READ | PROT_WRITE);
    check("commit inside a reservation", m == r + 4 * PG);
    check("write to the committed part", !faults(m, 1) && !faults(m + 15 * PG + 4000, 1));
    check("before it still faults", faults(r + 3 * PG, 0));
    check("after it still faults", faults(m + 16 * PG, 0));
    check("give back with MADV_DONTNEED", madvise(m, 8 * PG, MADV_DONTNEED) == 0);
    check("reads zero after that", !faults(m, 0) && m[0] == 0);
    check("and can be written again", !faults(m + 100, 1) && !faults(m + 7 * PG, 1));
    check("decommit with a PROT_NONE map over it", over(m, 4, PROT_NONE) == m);
    check("the decommitted part faults", faults(m, 0) && faults(m + 3 * PG, 1));
    check("the rest stays writable", !faults(m + 4 * PG, 1));
    check("commit it again", over(m, 4, PROT_READ | PROT_WRITE) == m && !faults(m, 1) && m[1] == 0);

    r = reserve(PROT_READ, 0);
    m = over(r + 8 * PG, 8, PROT_READ | PROT_WRITE);
    check("write inside a read only mapping", m == r + 8 * PG && !faults(m, 1));
    madvise(m, 8 * PG, MADV_DONTNEED);
    check("still writable after MADV_DONTNEED", !faults(m, 1));
    check("the read only part refuses a write", faults(r, 1) && !faults(r, 0));

    r = reserve(PROT_NONE, MAP_NORESERVE);
    munmap(r, 64 * PG);
    m = over(r, 4, PROT_READ | PROT_WRITE);
    check("fixed map in a hole", m == r && !faults(m, 1));
    madvise(m, 4 * PG, MADV_DONTNEED);
    check("still writable after MADV_DONTNEED there", !faults(m, 1) && m[1] == 0);

    m = mmap((void *)0xaa3846119000UL, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check("a hint above the user range is placed elsewhere", m != MAP_FAILED && !faults(m, 1));

    printf("mapfix %s (%d)\n", bad ? "FAILED" : "PASS", bad);
    return bad != 0;
}
