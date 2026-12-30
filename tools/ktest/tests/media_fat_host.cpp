// Host backend for src/drivers/media_fat.cpp: a sparse file image, 512-byte sector writes,
// and an optional trace of every sector written for power-cut prefix tests.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>

#include "../../../src/drivers/media_fat.h"

namespace {
    const uint32_t SECTOR = 512;

    struct HostIo {
        int fd;
        int trace;
        uint64_t sectors;
    };

    bool h_read(void* ctx, uint64_t off, uint32_t len, uint8_t* out) {
        HostIo* h = (HostIo*)ctx;
        uint32_t done = 0;
        while (done < len) {
            ssize_t n = pread(h->fd, out + done, len - done, (off_t)(off + done));
            if (n <= 0) return false;
            done += (uint32_t)n;
        }
        return true;
    }
    bool h_write_sector(HostIo* h, uint64_t off, const uint8_t* sec) {
        ssize_t n = pwrite(h->fd, sec, SECTOR, (off_t)off);
        if (n != (ssize_t)SECTOR) return false;
        if (h->trace >= 0) {
            uint64_t o = off;
            if (write(h->trace, &o, sizeof(o)) != (ssize_t)sizeof(o)) return false;
            if (write(h->trace, sec, SECTOR) != (ssize_t)SECTOR) return false;
        }
        return true;
    }
    bool h_write(void* ctx, uint64_t off, const void* src, uint32_t len,
                 uint8_t* scratch, uint32_t scratch_len) {
        HostIo* h = (HostIo*)ctx;
        if (!scratch || scratch_len < SECTOR) return false;
        const uint8_t* p = (const uint8_t*)src;
        uint64_t end = off + len;
        uint64_t s = (off / SECTOR) * SECTOR;
        while (s < end) {
            uint32_t take = 0;
            if (end > s) {
                uint64_t a = off > s ? off : s;
                uint64_t b = end < s + SECTOR ? end : s + SECTOR;
                if (b > a) take = (uint32_t)(b - a);
            }
            // read the old sector bytes (zero past end of file)
            memset(scratch, 0, SECTOR);
            ssize_t got = pread(h->fd, scratch, SECTOR, (off_t)s);
            if (got < 0) return false;
            if (take) {
                uint64_t a = off > s ? off : s;
                memcpy(scratch + (a - s), p + (a - off), take);
            }
            if (!h_write_sector(h, s, scratch)) return false;
            if (s + SECTOR <= s) return false;
            s += SECTOR;
        }
        return true;
    }
    bool h_flush(void* ctx) {
        HostIo* h = (HostIo*)ctx;
        return fsync(h->fd) == 0;
    }
    void* h_alloc(void*, uint32_t n) { return malloc(n); }
    void h_free(void*, void* p, uint32_t) { free(p); }
}

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: media_fat_host IMAGE [--trace FILE] remove REL | rename OLD NEW\n");
        return 2;
    }
    const char* image = argv[1];
    int arg = 2;
    const char* trace = nullptr;
    if (arg + 2 <= argc && strcmp(argv[arg], "--trace") == 0) {
        trace = argv[arg + 1];
        arg += 2;
    }
    HostIo h;
    h.fd = open(image, O_RDWR);
    if (h.fd < 0) { perror("open image"); return 2; }
    h.trace = -1;
    if (trace) {
        h.trace = open(trace, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (h.trace < 0) { perror("open trace"); close(h.fd); return 2; }
    }
    h.sectors = 0;
    MediaFatIo io = { &h, h_read, h_write, h_flush, h_alloc, h_free };
    uint8_t bs[90];
    memset(bs, 0, sizeof(bs));
    MediaFatGeom g;
    int rc = 1;
    if (!h_read(&h, 0, 90, bs)) rc = 1;
    else if (MediaFatParseGeom(bs, 0, &g) != 0) rc = 1;
    else if (arg + 2 == argc && strcmp(argv[arg], "remove") == 0) rc = MediaFatRemove(&g, &io, argv[arg + 1]);
    else if (arg + 3 == argc && strcmp(argv[arg], "rename") == 0) rc = MediaFatRename(&g, &io, argv[arg + 1], argv[arg + 2]);
    else { fprintf(stderr, "bad args\n"); rc = 2; }
    if (h.trace >= 0) close(h.trace);
    fsync(h.fd);
    close(h.fd);
    printf("rc=%d\n", rc);
    return 0;
}
