#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

static int fails;
static void chk(const char* name, int cond, long got) {
    if (cond) { printf("PASS %s\n", name); }
    else { printf("FAIL %s got=%ld errno=%d\n", name, got, errno); fails++; }
    fflush(stdout);
}
static int read_all(const char* p, char* buf, int cap) {
    int fd = open(p, O_RDONLY);
    if (fd < 0) return -1;
    int n = 0;
    while (n < cap - 1) { int r = (int)read(fd, buf + n, (size_t)(cap - 1 - n)); if (r <= 0) break; n += r; }
    close(fd); buf[n] = 0; return n;
}

int main(int argc, char** argv) {
    if (argc < 2) { printf("usage: fileops DIR [full] [tag]\n"); return 2; }
    const char* dir = argv[1];
    int dofull = argc > 2 && strcmp(argv[2], "full") == 0;
    const char* tag = argc > 3 ? argv[3] : "ops";
    char f[512], g[512];
    snprintf(f, sizeof(f), "%s/%s.bin", dir, tag);
    snprintf(g, sizeof(g), "%s/%s.fill", dir, tag);
    char buf[16384];
    unlink(f); unlink(g);
    int fd = open(f, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    chk("create with O_TRUNC", fd >= 0, fd);
    if (fd < 0) { printf("fileops done fail=%d\n", fails); return 1; }
    int r = (int)write(fd, "0123456789", 10);
    close(fd);
    chk("write 10 bytes", r == 10, r);
    struct stat st;
    chk("size is 10", stat(f, &st) == 0 && st.st_size == 10, stat(f, &st) == 0 ? (long)st.st_size : -1);

    fd = open(f, O_WRONLY | O_APPEND);
    chk("open O_APPEND", fd >= 0, fd);
    r = fd >= 0 ? (int)write(fd, "ABC", 3) : -1;
    chk("append ABC", r == 3, r);
    r = fd >= 0 ? (int)write(fd, "DEF", 3) : -1;
    chk("append DEF on same fd", r == 3, r);
    off_t off = fd >= 0 ? lseek(fd, 0, SEEK_SET) : -1;
    chk("lseek on O_APPEND fd", off == 0, (long)off);
    r = fd >= 0 ? (int)write(fd, "G", 1) : -1;
    chk("O_APPEND ignores lseek", r == 1, r);
    if (fd >= 0) close(fd);
    int n = read_all(f, buf, sizeof(buf));
    chk("appended content and size", n == 17 && memcmp(buf, "0123456789ABCDEFG", 17) == 0, n);

    fd = open(f, O_RDWR);
    chk("open O_RDWR", fd >= 0, fd);
    off = fd >= 0 ? lseek(fd, 5, SEEK_SET) : -1;
    chk("lseek SEEK_SET 5", off == 5, (long)off);
    r = fd >= 0 ? (int)write(fd, "ZZ", 2) : -1;
    chk("write at offset 5", r == 2, r);
    off = fd >= 0 ? lseek(fd, 0, SEEK_END) : -1;
    chk("lseek SEEK_END", off == 17, (long)off);
    r = fd >= 0 ? (int)write(fd, "!", 1) : -1;
    chk("write at end after seek", r == 1, r);
    char pre[8] = {0};
    r = fd >= 0 ? (int)pread(fd, pre, 4, 4) : -1;
    chk("pread sees seek write", r == 4 && memcmp(pre, "4ZZ7", 4) == 0, r);
    if (fd >= 0) close(fd);
    n = read_all(f, buf, sizeof(buf));
    chk("random write content", n == 18 && memcmp(buf, "01234ZZ789ABCDEFG!", 18) == 0, n);

    fd = open(f, O_RDWR);
    r = fd >= 0 ? ftruncate(fd, 5) : -1;
    chk("ftruncate shrink to 5", r == 0 && fstat(fd, &st) == 0 && st.st_size == 5, r);
    char head[8] = {0};
    r = fd >= 0 ? (int)pread(fd, head, 5, 0) : -1;
    chk("shrink keeps first bytes", r == 5 && memcmp(head, "01234", 5) == 0, r);
    r = fd >= 0 ? ftruncate(fd, 20) : -1;
    chk("ftruncate grow to 20", r == 0 && fstat(fd, &st) == 0 && st.st_size == 20, r);
    char tail[24];
    memset(tail, 0x5a, sizeof(tail));
    r = fd >= 0 ? (int)pread(fd, tail, 15, 5) : -1;
    int z = 1;
    for (int i = 0; i < 15; i++) if (tail[i] != 0) z = 0;
    chk("grown bytes read as zeros", r == 15 && z, r);
    if (fd >= 0) close(fd);

    fd = open(f, O_WRONLY | O_TRUNC);
    chk("reopen with O_TRUNC", fd >= 0 && fstat(fd, &st) == 0 && st.st_size == 0, fd >= 0 ? (long)st.st_size : fd);
    r = fd >= 0 ? (int)write(fd, "new", 3) : -1;
    if (fd >= 0) close(fd);
    chk("write after truncate", r == 3, r);
    n = read_all(f, buf, sizeof(buf));
    chk("truncate content", n == 3 && memcmp(buf, "new", 3) == 0, n);

    if (dofull) {
        char base[512];
        snprintf(base, sizeof(base), "%s/%s.base", dir, tag);
        unlink(base);
        static char bdata[8192];
        int fb = open(base, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        chk("create full-block base file", fb >= 0, fb);
        if (fb >= 0) {
            for (int i = 0; i < (int)sizeof(bdata); i++) bdata[i] = 'Z';
            int wb = (int)write(fb, bdata, sizeof(bdata));
            close(fb);
            chk("write full-block base file", wb == (int)sizeof(bdata), wb);
        }
        int fg = open(g, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        chk("create fill file", fg >= 0, fg);
        static char chunk[65536];
        for (int i = 0; i < (int)sizeof(chunk); i++) chunk[i] = (char)(i * 7 + 3);
        long long total = 0;
        int last = 0, enospc = 0;
        if (fg >= 0) {
            for (int k = 0; k < 4096; k++) {
                int w = (int)write(fg, chunk, sizeof(chunk));
                if (w < 0) { if (errno == ENOSPC || errno == EDQUOT) enospc = 1; else last = -1; break; }
                if (w == 0) { last = -1; break; }
                total += w;
                if (w < (int)sizeof(chunk)) {
                    int w2 = (int)write(fg, chunk, sizeof(chunk) - (size_t)w);
                    if (w2 < 0 && (errno == ENOSPC || errno == EDQUOT)) { enospc = 1; break; }
                    if (w2 > 0) total += w2;
                }
            }
            if (last == 0) {
                int w = (int)write(fg, "x", 1);
                if (w < 0 && (errno == ENOSPC || errno == EDQUOT)) enospc = 1;
            }
            if (fg >= 0) close(fg);
        }
        chk("full disk write ends with ENOSPC", last == 0 && enospc && total > 0, total);
        struct stat st2;
        chk("fill file size matches bytes written", stat(g, &st2) == 0 && st2.st_size == total, stat(g, &st2) == 0 ? (long)st2.st_size : -1);
        n = read_all(f, buf, sizeof(buf));
        chk("existing file intact on full disk", n == 3 && memcmp(buf, "new", 3) == 0, n);
        fd = open(base, O_WRONLY | O_APPEND);
        errno = 0;
        r = fd >= 0 ? (int)write(fd, "x", 1) : 999;
        int e = errno;
        chk("append needing a block on a full disk is ENOSPC", r < 0 && (e == ENOSPC || e == EDQUOT), r < 0 ? e : r);
        if (fd >= 0) close(fd);
        struct stat stb;
        chk("failed append did not change the base file", stat(base, &stb) == 0 && stb.st_size == 8192, stat(base, &stb) == 0 ? (long)stb.st_size : -1);
        unlink(g);
        fd = open(base, O_WRONLY | O_APPEND);
        r = fd >= 0 ? (int)write(fd, "x", 1) : -1;
        if (fd >= 0) close(fd);
        chk("append works again after freeing space", r == 1, r);
        n = read_all(base, buf, sizeof(buf));
        chk("appended after unlink content", n == 8193 && buf[0] == 'Z' && buf[8192] == 'x', n);
        unlink(base);
    }
    printf("fileops done fail=%d\n", fails);
    return fails ? 1 : 0;
}
