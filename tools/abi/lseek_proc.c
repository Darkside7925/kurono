#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>

static int fails;
#define FAIL(...) do { printf("lsp: FAIL "); printf(__VA_ARGS__); printf("\n"); fails++; } while (0)

int main(void) {
    int fd = open("/proc/stat", O_RDONLY);
    if (fd < 0) { printf("lsp: FAILED open stat errno=%d\n", errno); return 1; }
    char a[32], b[32];
    ssize_t n = read(fd, a, 16);
    if (n != 16) FAIL("read stat n=%d errno=%d", (int)n, errno);
    else if (lseek(fd, 0, SEEK_SET) != 0) FAIL("lseek stat rewind ret=%ld errno=%d", (long)lseek(fd, 0, SEEK_SET), errno);
    else {
        ssize_t n2 = read(fd, b, 16);
        if (n2 != 16) FAIL("read stat after rewind n=%d", (int)n2);
        else printf("lsp: OK rewind\n");
        long cur = lseek(fd, 0, SEEK_CUR);
        if (cur != 16) FAIL("lseek cur=%ld want 16", cur);
        else if (lseek(fd, 5, SEEK_SET) != 5) FAIL("lseek set 5 failed");
        else printf("lsp: OK set\n");
    }
    close(fd);

    fd = open("/proc/version", O_RDONLY);
    if (fd < 0) { printf("lsp: FAILED open version errno=%d\n", errno); return 1; }
    char c[64], d[64];
    ssize_t p1 = pread(fd, c, 32, 0);
    ssize_t p2 = pread(fd, d, 32, 0);
    if (p1 != 32) FAIL("pread1 n=%d errno=%d", (int)p1, errno);
    else if (p2 != 32) FAIL("pread2 at 0 after pread1 n=%d errno=%d", (int)p2, errno);
    else if (memcmp(c, d, 32) != 0) FAIL("pread twice differed");
    else printf("lsp: OK pread\n");
    close(fd);
    if (fails) { printf("lsp: FAILED %d\n", fails); return 1; }
    printf("lsp: PASS\n");
    return 0;
}
