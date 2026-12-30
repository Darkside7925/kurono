// host check: a directory block read failure must be an error from Ext4::ListDir, never a short
// listing that a backup would take as the end of the directory.
#include "../../src/linux/ext4.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int g_fd = -1;
static uint64_t g_fail_off = ~0ull;
static int g_fail_all = 0;
static int img_read(uint64_t off, uint32_t len, void* buf, void*) {
    if (g_fail_all || off == g_fail_off) return -1;
    ssize_t n = pread(g_fd, buf, len, (off_t)off);
    return n == (ssize_t)len ? 0 : -1;
}
static int img_write(uint64_t off, uint32_t len, const void* buf, void*) {
    ssize_t n = pwrite(g_fd, buf, len, (off_t)off);
    return n == (ssize_t)len ? 0 : -1;
}

int main(int argc, char** argv) {
    if (argc < 3) { fprintf(stderr, "usage: listfail setup|check IMAGE [OFFSET]\n"); return 2; }
    const char* mode = argv[1];
    g_fd = open(argv[2], O_RDWR);
    if (g_fd < 0) { perror("open"); return 2; }
    int m = Ext4::Mount(img_read, img_write, nullptr, 0);
    if (m != 0) { printf("FAIL mount %d\n", m); return 1; }
    int fails = 0;
    if (!strcmp(mode, "setup")) {
        if (Ext4::Mkdir("/lf", 0755) != 0) { printf("FAIL mkdir\n"); fails++; }
        char name[400], path[512];
        memset(name, 'n', 240); name[240] = 0;
        uint8_t data[16] = {1,2,3,4};
        for (int i = 0; i < 20; i++) {
            snprintf(path, sizeof(path), "/lf/%02d_%s_%02d", i, name, i);
            if (Ext4::WriteFile(path, data, sizeof(data)) != (int)sizeof(data)) { printf("FAIL write %d\n", i); fails++; break; }
        }
        char longp[600];
        memset(longp, 'x', 300); longp[300] = 0;
        int lr = Ext4::CreateFile(longp, 0644);
        if (lr != -36) { printf("FAIL create 300-byte name rc=%d\n", lr); fails++; }
        else printf("PASS create 300-byte name is ENAMETOOLONG\n");
        if (Ext4::Mkdir("/cr", 0755) != 0 || Ext4::WriteFile("/cr/a", data, 1) != 1) { printf("FAIL mkdir /cr\n"); fails++; }
        if (Ext4::Mkdir("/bi", 0755) != 0 || Ext4::WriteFile("/bi/a", data, 1) != 1) { printf("FAIL mkdir /bi\n"); fails++; }
        Ext4::Unmount();
        close(g_fd);
        printf(fails ? "LISTFAIL SETUP FAIL\n" : "LISTFAIL SETUP PASS\n");
        return fails ? 1 : 0;
    }
    if (!strcmp(mode, "check") || !strcmp(mode, "corruptrec") || !strcmp(mode, "badinode")) {
        static Ext4DirInfo ents[64];
        const char* path = "/lf";
        if (!strcmp(mode, "check")) {
            if (argc < 4) { printf("FAIL no offset\n"); return 1; }
            g_fail_off = strtoull(argv[3], nullptr, 0);
        } else if (!strcmp(mode, "corruptrec")) path = "/cr";
        else path = "/bi";
        int n = Ext4::ListDir(path, ents, 64);
        printf("listdir %s rc=%d\n", path, n);
        if (n >= 0) { printf("FAIL a bad directory entry or block returned %d names\n", n); fails++; }
        else printf("PASS bad directory entry or block is an error\n");
        Ext4::Unmount();
        close(g_fd);
        printf(fails ? "LISTFAIL FAIL\n" : "LISTFAIL PASS\n");
        return fails ? 1 : 0;
    }
    return 2;
}
