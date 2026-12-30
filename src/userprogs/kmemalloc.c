// kmemalloc - allocates more anonymous memory than the machine has RAM, keeps all of it live, then
// verifies every byte. It is the userspace gate for KMemX. With the compressor on, cold pages move to
// the pool, so the sum can exceed RAM. On the same boot with kurono.kmemx=0 the fill dies on OOM at
// roughly the free frame count. Shape:

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/sysinfo.h>

#define MAXCH 8192

static void logs(const char* s) { (void)!write(2, s, strlen(s)); }
static void logu(unsigned long v) {
    char t[24]; int k = 0;
    if (v == 0) t[k++] = '0';
    while (v) { t[k++] = (char)('0' + v % 10); v /= 10; }
    char b[24]; int n = 0;
    while (k) b[n++] = t[--k];
    (void)!write(2, b, (size_t)n);
}

// one 8-byte word of a page: depends on the page address (so aliasing another
// page's frame is a mismatch) and on idx & 255 (so a page is 256 words repeated
// twice: compressible, but not trivially so).
static inline uint64_t wordval(uint64_t page_va, unsigned idx) {
    uint64_t x = page_va ^ ((uint64_t)(idx & 255u) * 0x9E3779B97F4A7C15ULL) ^ 0xC2B2AE3D27D4EB4FULL;
    x ^= x >> 30; x *= 0xBF58476D1CE4E5B9ULL;
    x ^= x >> 27; x *= 0x94D049BB133111EBULL;
    x ^= x >> 31;
    return x;
}

static void fill_chunk(uint8_t* base, unsigned long bytes) {
    for (unsigned long off = 0; off < bytes; off += 4096) {
        uint64_t* p = (uint64_t*)(base + off);
        uint64_t va = (uint64_t)(uintptr_t)p;
        for (unsigned w = 0; w < 512; w++) p[w] = wordval(va, w);
    }
}

static unsigned long verify_chunk(uint8_t* base, unsigned long bytes) {
    unsigned long bad = 0;
    for (unsigned long off = 0; off < bytes; off += 4096) {
        uint64_t* p = (uint64_t*)(base + off);
        uint64_t va = (uint64_t)(uintptr_t)p;
        for (unsigned w = 0; w < 512; w++) {
            uint64_t want = wordval(va, w);
            if (p[w] != want) {
                if (bad < 4) {
                    logs("[kmemalloc] MISMATCH off="); logu(off);
                    logs(" w="); logu((unsigned long)w);
                    logs(" got="); logu((unsigned long)p[w]);
                    logs(" want="); logu((unsigned long)want); logs("\n");
                }
                bad++;
            }
        }
    }
    return bad;
}

int main(int argc, char** argv) {
    struct sysinfo si;
    if (sysinfo(&si) != 0) { logs("[kmemalloc] sysinfo failed\n"); return 2; }
    unsigned long unit = si.mem_unit ? si.mem_unit : 1;
    unsigned long total_mb = (si.totalram * unit) >> 20;
    unsigned long free_mb  = (si.freeram * unit) >> 20;

    unsigned long target_mb = argc > 1 ? strtoul(argv[1], 0, 10) : 0;
    unsigned long chunk_mb  = argc > 2 ? strtoul(argv[2], 0, 10) : 16;
    unsigned long settle_ms = argc > 3 ? strtoul(argv[3], 0, 10) : 100;
    if (target_mb == 0) target_mb = total_mb + total_mb / 5;   // 120%: over RAM on purpose
    if (chunk_mb == 0 || chunk_mb > 1024) chunk_mb = 16;
    if (settle_ms > 5000) settle_ms = 5000;

    logs("[kmemalloc] totalram_mb="); logu(total_mb);
    logs(" freeram_mb="); logu(free_mb);
    logs(" target_mb="); logu(target_mb);
    logs(" chunk_mb="); logu(chunk_mb);
    logs(" settle_ms="); logu(settle_ms); logs("\n");

    static uint8_t* ch[MAXCH];
    int nch = 0;
    unsigned long have_mb = 0;
    unsigned long huge = (chunk_mb << 20);

    // the fill phase maps and writes each chunk, yielding between chunks so the scanner can
    // move settled chunks into the pool. A chunk is never unmapped here. All of it has to
    // stay live, or the fill does not test anything.
    for (; have_mb + chunk_mb <= target_mb && nch < MAXCH; nch++) {
        void* p = mmap(0, huge, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) {
            logs("[kmemalloc] mmap stopped at mb="); logu(have_mb); logs("\n");
            break;
        }
        ch[nch] = (uint8_t*)p;
        fill_chunk(ch[nch], huge);
        have_mb += chunk_mb;
        if ((nch & 3) == 0 || have_mb >= target_mb) {
            logs("[kmemalloc] filled_mb="); logu(have_mb);
            logs(" chunks="); logu((unsigned long)(nch + 1)); logs("\n");
        }
        if (settle_ms) usleep((useconds_t)settle_ms * 1000);
    }
    logs("[kmemalloc] fill done mb="); logu(have_mb);
    logs(" chunks="); logu((unsigned long)nch); logs("\n");
    if (nch == 0) { logs("[kmemalloc] OVERALL FAIL no memory mapped\n"); return 2; }

    // let the last chunks settle into the pool before reading anything back.
    if (settle_ms) usleep((useconds_t)settle_ms * 4 * 1000);

    // Verify phase: check each chunk, then give its frames back so the next chunk can be decompressed.
    // Every byte is still checked. Verify the newest chunk first. The fill runs to the edge, so almost
    // no frame is free at the end. A fully compressed 16 MB chunk, the oldest one the scanner reached,
    // would need 16 MB of fresh frames to fault back in.
    unsigned long bad = 0;
    unsigned long off_mb = 0;
    int nv = 0;
    for (int c = nch - 1; c >= 0; c--) {
        bad += verify_chunk(ch[c], huge);
        nv++;
        if ((nv & 3) == 0 || c == 0) {
            logs("[kmemalloc] verified_mb="); logu(off_mb + chunk_mb);
            logs(" bad="); logu(bad); logs("\n");
        }
        munmap(ch[c], huge);
        off_mb += chunk_mb;
        if (settle_ms) usleep((useconds_t)(settle_ms / 2) * 1000);
    }

    logs(bad == 0 ? "[kmemalloc] OVERALL PASS mb=" : "[kmemalloc] OVERALL FAIL mb=");
    logu(have_mb); logs(" bad="); logu(bad); logs("\n");
    return bad == 0 ? 0 : 1;
}
// end of file.
