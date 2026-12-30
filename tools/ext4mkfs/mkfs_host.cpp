// host driver for Ext4Mkfs::Format / MakeLayout against a plain image file.
// part of the mkfs worker's host harness (tools/ext4mkfs/run.sh).

#include "../../src/fs/ext4_mkfs.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

static int g_fd = -1;

static int h_read(uint64_t off, uint32_t len, void* buf, void* ctx) {
    (void)ctx;
    ssize_t r = pread(g_fd, buf, len, (off_t)off);
    return r == (ssize_t)len ? 0 : -1;
}

static int h_write(uint64_t off, uint32_t len, const void* buf, void* ctx) {
    (void)ctx;
    ssize_t r = pwrite(g_fd, buf, len, (off_t)off);
    return r == (ssize_t)len ? 0 : -1;
}

static bool h_flush(void* ctx) { (void)ctx; return true; }

static void progress(uint32_t pct, void* a) {
    (void)a;
    if (pct == 0 || pct == 100 || pct % 10 == 0) fprintf(stderr, "  progress %u%%\n", pct);
}

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s format|layout IMAGE [--no-journal] [--journal-blocks N] [--ratio N] [--label S]\n", argv[0]);
        return 2;
    }
    const char* cmd = argv[1];
    const char* path = argv[2];
    g_fd = open(path, O_RDWR);
    if (g_fd < 0) { perror("open"); return 1; }
    struct stat st;
    if (fstat(g_fd, &st) != 0) { perror("fstat"); close(g_fd); return 1; }
    uint64_t bytes = (uint64_t)st.st_size;

    Ext4MkfsOpts o;
    memset(&o, 0, sizeof(o));
    o.block_size = 4096;
    o.inode_ratio = 16384;
    o.journal = true;
    o.label = "KURONO-DATA";
    uint64_t part_off = 0;
    uint64_t fmt_bytes = bytes;
    for (int i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "--no-journal")) {
            o.journal = false;
        } else if (!strcmp(argv[i], "--part-offset") && i + 1 < argc) {
            part_off = strtoull(argv[++i], nullptr, 0);
        } else if (!strcmp(argv[i], "--bytes") && i + 1 < argc) {
            fmt_bytes = strtoull(argv[++i], nullptr, 0);
        } else if (!strcmp(argv[i], "--journal-blocks") && i + 1 < argc) {
            o.journal_blocks = (uint32_t)strtoul(argv[++i], nullptr, 10);
        } else if (!strcmp(argv[i], "--ratio") && i + 1 < argc) {
            o.inode_ratio = (uint32_t)strtoul(argv[++i], nullptr, 10);
        } else if (!strcmp(argv[i], "--label") && i + 1 < argc) {
            o.label = argv[++i];
        } else if (!strcmp(argv[i], "--block-size") && i + 1 < argc) {
            o.block_size = (uint32_t)strtoul(argv[++i], nullptr, 10);
        } else if (!strcmp(argv[i], "--uuid") && i + 1 < argc) {
            const char* u = argv[++i];
            for (int k = 0; k < 16; k++) {
                char b[3] = { u[k * 2], u[k * 2 + 1], 0 };
                if (!b[0] || !b[1]) break;
                o.uuid[k] = (uint8_t)strtoul(b, nullptr, 16);
            }
        }
    }

    Ext4DevOps dev;
    memset(&dev, 0, sizeof(dev));
    dev.read = h_read;
    dev.write = h_write;
    dev.flush = h_flush;
    dev.ctx = nullptr;
    dev.flush_ctx = nullptr;
    dev.part_offset = part_off;
    dev.dev_id = 1;
    if (part_off > bytes || fmt_bytes > bytes - part_off) {
        fprintf(stderr, "mkfs: range [%llu,%llu) outside image (%llu)\n",
                (unsigned long long)part_off,
                (unsigned long long)(part_off + fmt_bytes), (unsigned long long)bytes);
        close(g_fd);
        return 2;
    }

    int rc;
    if (!strcmp(cmd, "format")) rc = Ext4Mkfs::Format(dev, fmt_bytes, o, progress, nullptr);
    else if (!strcmp(cmd, "layout")) rc = Ext4Mkfs::MakeLayout(dev);
    else { fprintf(stderr, "unknown command %s\n", cmd); close(g_fd); return 2; }

    close(g_fd);
    if (rc != 0) {
        fprintf(stderr, "mkfs: %s failed rc=%d\n", cmd, rc);
        return 1;
    }
    printf("mkfs: %s ok (%llu bytes)\n", cmd, (unsigned long long)bytes);
    return 0;
}
