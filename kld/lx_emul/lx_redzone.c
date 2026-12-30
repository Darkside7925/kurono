// lx_redzone.c - find writes behind a heap buffer (make driver=X redzone=1, debug builds only).
// every allocation of the container gets 16 known bytes and the caller's address behind it. they are
// checked when the buffer is freed, so an overflow names its owner on every run instead of
// crashing one start in twenty. works for libc's own buffers too: the linker wraps the calls.
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/mman.h>

void lx_log(const char *s);
void lx_log_hex(unsigned long v);
void lx_log_u(unsigned long v);
void *__real_malloc(size_t n);
void __real_free(void *p);
int __real_posix_memalign(void **out, size_t align, size_t n);
size_t __real_malloc_usable_size(void *p);

#define ZONE 24          // 16 pattern bytes, 8 bytes caller
#define PAT  0xA5

static void *arm(void *p, size_t n, void *who)
{
    uint64_t w = (uint64_t)(uintptr_t)who;
    if (!p) return p;
    memset((char *)p + n, PAT, 16);
    memcpy((char *)p + n + 16, &w, 8);
    return p;
}

static size_t check(void *p, const char *when, void *who)
{
    size_t n = __real_malloc_usable_size(p) - ZONE;   // musl keeps the exact size
    unsigned char *z = (unsigned char *)p + n;
    static int said;
    for (int i = 0; i < 16; i++) {
        uint64_t w;
        if (z[i] == PAT) continue;
        if (__atomic_fetch_add(&said, 1, __ATOMIC_RELAXED) > 40) return n;
        memcpy(&w, z + 16, 8);
        lx_log("[redzone] overflow, buffer size "); lx_log_u(n);
        lx_log(" first bad byte +"); lx_log_u((unsigned long)i);
        lx_log(" value 0x"); lx_log_hex(z[i]);
        lx_log(" allocated by 0x"); lx_log_hex(w);
        lx_log(" "); lx_log(when); lx_log(" by 0x"); lx_log_hex((unsigned long)who);
        lx_log("\n");
        return n;
    }
    return n;
}

// the kernel style calls sit between a driver and malloc: note the driver's address first
static __thread void *outer;
#define WHO (outer ? outer : __builtin_return_address(0))
#define PASS(ret, name, args, call) \
    ret __real_##name args; \
    ret __wrap_##name args { void *was = outer; if (!was) outer = __builtin_return_address(0); \
        ret r = __real_##name call; outer = was; return r; }
PASS(void *, __kmalloc_noprof, (size_t n, unsigned f), (n, f))
PASS(void *, __kmalloc_node_noprof, (size_t n, unsigned f, int d), (n, f, d))
PASS(void *, __kmalloc_node_track_caller_noprof, (size_t n, unsigned f, int d, unsigned long c), (n, f, d, c))
PASS(void *, __kmalloc_large_noprof, (size_t n, unsigned f), (n, f))
PASS(void *, __kmalloc_cache_noprof, (void *s, unsigned f, size_t n), (s, f, n))
PASS(void *, kmem_cache_alloc_noprof, (void *s, unsigned f), (s, f))
void __real_kfree(const void *p);
void __wrap_kfree(const void *p) { void *was = outer; if (!was) outer = __builtin_return_address(0); __real_kfree(p); outer = was; }

static void *get(size_t n, void *who)
{
    if (n > (size_t)-1 / 2) { errno = ENOMEM; return 0; }
    return arm(__real_malloc(n + ZONE), n, who);
}

void *__wrap_malloc(size_t n) { return get(n, WHO); }
void *__wrap_calloc(size_t a, size_t b)
{
    size_t n;
    if (__builtin_mul_overflow(a, b, &n)) { errno = ENOMEM; return 0; }
    void *p = get(n, WHO);
    return p ? memset(p, 0, n) : p;
}
void __wrap_free(void *p)
{
    int e = errno;
    if (p) check(p, "freed", WHO);
    __real_free(p);
    errno = e;
}
void *__wrap_realloc(void *p, size_t n)
{
    void *q = get(n, WHO);
    if (!p || !q) return q;
    size_t o = check(p, "resized", WHO);
    memcpy(q, p, o < n ? o : n);
    __real_free(p);
    return q;
}
int __wrap_posix_memalign(void **out, size_t align, size_t n)
{
    int rc = __real_posix_memalign(out, align, n + ZONE);
    if (!rc) arm(*out, n, WHO);
    return rc;
}
size_t __wrap_malloc_usable_size(void *p) { return p ? __real_malloc_usable_size(p) - ZONE : 0; }

// memory from the broker is zero when a driver gets it. if it is not, flush the page's translation and
// read again: zero then means this cpu looked through a stale one, at the page that was there before.
long __real_lx_broker_call(unsigned int op, unsigned long a0, unsigned long a1, unsigned long a2, unsigned long a3);
static void dma_zero(volatile unsigned long *va, unsigned long pages, const char *when)
{
    unsigned long bad = 0, first = 0, val = 0;
    for (unsigned long i = 0; i < pages * 512; i++)
        if (va[i]) { if (!bad++) { first = i; val = va[i]; } }
    if (!bad) return;
    void *pg = (void *)((unsigned long)(va + first) & ~4095ul);
    mprotect(pg, 4096, PROT_READ); mprotect(pg, 4096, PROT_READ | PROT_WRITE);
    unsigned long again = va[first];
    lx_log("[redzone] dma memory not zero "); lx_log(when); lx_log(": pages "); lx_log_u(pages);
    lx_log(" bad words "); lx_log_u(bad); lx_log(" first at page "); lx_log_u(first / 512);
    lx_log(" value 0x"); lx_log_hex(val); lx_log(" after a flush 0x"); lx_log_hex(again);
    lx_log(" va 0x"); lx_log_hex((unsigned long)va); lx_log("\n");
}
long __wrap_lx_broker_call(unsigned int op, unsigned long a0, unsigned long a1, unsigned long a2, unsigned long a3)
{
    long rc = __real_lx_broker_call(op, a0, a1, a2, a3);
    if (op == 0x0021u && rc >= 0) {       // dma alloc: a0 address, a1 pages
        dma_zero((void *)a0, a1, "at once");
        if (a1 > 32) { usleep(30000); dma_zero((void *)a0, a1, "30 ms later"); }
    }
    return rc;
}
// end of file.
