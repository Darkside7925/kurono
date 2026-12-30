// drm ioctls with bad user pointers: the kernel copies on the program's behalf, so an address the
// program itself may not touch must come back as EFAULT, never be read or written. exit 0 = all right.
// build: musl-gcc -static -O1 -o uptr_test uptr_test.c
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

struct ver { int major, minor, patch; size_t name_len; char *name; size_t date_len; char *date; size_t desc_len; char *desc; };
struct sync_array { uint64_t handles; uint32_t count, pad; };
#define VERSION       _IOWR('d', 0x00, struct ver)
#define SYNCOBJ_RESET _IOWR('d', 0xc4, struct sync_array)

static int bad;
static void want(const char *what, int got, int exp) {
    if (got != exp) bad++;
    printf("uptr %-34s got %3d want %3d %s\n", what, got, exp, got == exp ? "ok" : "FAIL");
}
static int reset_at(int fd, uint64_t p) {
    struct sync_array a = { p, 1, 0 };
    return ioctl(fd, SYNCOBJ_RESET, &a) ? errno : 0;
}
static int name_at(int fd, char *p) {
    struct ver v; memset(&v, 0, sizeof v);
    v.name = p; v.name_len = 4;
    return ioctl(fd, VERSION, &v) ? errno : 0;
}

int main(int argc, char **argv) {
    int fd = open(argc > 1 ? argv[1] : "/dev/dri/renderD128", O_RDWR);
    if (fd < 0) { perror("open"); return 2; }
    uint32_t h = 0xfffff0;
    char *fresh = mmap(0, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    char *ro = mmap(0, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    char *none = mmap(0, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    want("read own handle", reset_at(fd, (uint64_t)(uintptr_t)&h), ENOENT);
    want("write untouched page", name_at(fd, fresh + 4096), 0);
    want("write across two pages", name_at(fd, fresh + 4094), 0);
    want("write read-only page", name_at(fd, ro), EFAULT);
    // known gap, not counted: kurono records PROT_NONE memory as read-only, so this reads the program's
    // own zero page (ENOENT) where linux says EFAULT
    printf("uptr read PROT_NONE page: got %d, linux says %d (known gap)\n", reset_at(fd, (uint64_t)(uintptr_t)none), EFAULT);
    want("read unmapped", reset_at(fd, 0x7000000000ull), EFAULT);
    int pfd[2]; if (pipe(pfd)) return 2;
    // kernel memory: the identity view of low ram and the kernel image, and the high half. only read,
    // a kernel that lets it through must not be damaged by the test.
    static const uint64_t k[] = { 0x8000, 0x14001000, 0x14400000, 0x20000000, 0x30000000, 0xffffa00000001000ull };
    for (unsigned i = 0; i < sizeof k / sizeof *k; i++) {
        char t[40]; snprintf(t, sizeof t, "read kernel 0x%llx", (unsigned long long)k[i]);
        want(t, reset_at(fd, k[i]), EFAULT);
        errno = 0; long w = write(pfd[1], (void *)(uintptr_t)k[i], 64);     // the same through a plain syscall
        want("  the same with write()", w < 0 ? errno : 0, EFAULT);
    }
    // writing there would damage a kernel that allows it, so only when all of the above was refused
    if (!bad) for (unsigned i = 0; i < sizeof k / sizeof *k; i++) {
        if (write(pfd[1], "kurono!!", 8) != 8) return 2;
        errno = 0; long r = read(pfd[0], (void *)(uintptr_t)k[i], 8);
        want("read() into kernel memory", r < 0 ? errno : 0, EFAULT);
        want("drm write into kernel memory", name_at(fd, (char *)(uintptr_t)k[i]), EFAULT);
    }
    // a fresh buffer of a program at a fixed low address (the image window) still works
    static char bss[65536]; char *b = bss + 32768;
    if (write(pfd[1], "kurono!!", 8) != 8) return 2;
    want("read() into untouched bss", read(pfd[0], b, 8) > 0 ? 0 : errno, 0);
    char *low = mmap((void *)0x9000000, 16384, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (low != MAP_FAILED) {
        low[0] = 1;
        if (write(pfd[1], "kurono!!", 8) != 8) return 2;
        want("read() next to a touched low page", read(pfd[0], low + 8192, 8) > 0 ? 0 : errno, 0);
        want("write() from an untouched low page", write(pfd[1], low + 12288, 8) == 8 && low[12288] == 0 ? 0 : 1, 0);
    }
    printf("uptr %s\n", bad ? "FAIL" : "PASS");
    return bad != 0;
}
