// host harness for the vendored lwext4 (src/third_party/lwext4).
//
//   lwtest fill   IMG   write/read/rename/unlink/large files/many dirs, clean umount
//   lwtest crash  IMG   start journaling, write, then _exit(0): a dirty journal
//   lwtest recover IMG  mount rw, ext4_recover, umount (the kernel bridge's path)
//   lwtest verify IMG   read back what the crash phase wrote
//
// run.sh drives mkfs.ext4 + e2fsck around these. This is the library-level
// proof that the ported sources and the replay path work; the kernel test then
// proves the same through BlockDev.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>

#include <ext4.h>

#define MP "/lw/"
#define SECTOR 512

static struct {
    int fd;
    struct ext4_blockdev_iface iface;
    struct ext4_blockdev bd;
    uint8_t bbuf[SECTOR];
} D;

static int bd_open(struct ext4_blockdev* b) { (void)b; return 0; }
static int bd_close(struct ext4_blockdev* b) { (void)b; return 0; }

static int bd_bread(struct ext4_blockdev* b, void* buf, uint64_t blk, uint32_t cnt) {
    (void)b;
    off_t off = (off_t)(blk * SECTOR);
    size_t len = (size_t)cnt * SECTOR;
    return pread(D.fd, buf, len, off) == (ssize_t)len ? 0 : 5;
}

static int bd_bwrite(struct ext4_blockdev* b, const void* buf, uint64_t blk, uint32_t cnt) {
    (void)b;
    off_t off = (off_t)(blk * SECTOR);
    size_t len = (size_t)cnt * SECTOR;
    return pwrite(D.fd, buf, len, off) == (ssize_t)len ? 0 : 5;
}

static int disk_up(const char* img, int writable) {
    D.fd = open(img, writable ? O_RDWR : O_RDONLY);
    if (D.fd < 0) { perror("open image"); return -1; }
    struct stat st;
    if (fstat(D.fd, &st) != 0 || st.st_size % SECTOR) {
        fprintf(stderr, "image size is not a multiple of %d\n", SECTOR);
        return -1;
    }
    memset(&D.iface, 0, sizeof(D.iface));
    memset(&D.bd, 0, sizeof(D.bd));
    D.iface.open = bd_open;
    D.iface.bread = bd_bread;
    D.iface.bwrite = bd_bwrite;
    D.iface.close = bd_close;
    D.iface.ph_bsize = SECTOR;
    D.iface.ph_bcnt = (uint64_t)st.st_size / SECTOR;
    D.iface.ph_bbuf = D.bbuf;
    D.bd.bdif = &D.iface;
    D.bd.part_offset = 0;
    D.bd.part_size = (uint64_t)st.st_size;
    if (ext4_device_register(&D.bd, "lw") != 0) {
        fprintf(stderr, "device register failed\n");
        return -1;
    }
    return 0;
}

static uint32_t pat(uint32_t seed, uint64_t off) {
    uint32_t x = seed ^ (uint32_t)off ^ (uint32_t)(off >> 32);
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    return x;
}

static int write_pattern(const char* path, uint64_t len, uint32_t seed) {
    ext4_file f;
    int r = ext4_fopen(&f, path, "w");
    if (r != 0) { fprintf(stderr, "fopen %s: %d\n", path, r); return -1; }
    uint8_t* buf = malloc(65536);
    uint64_t off = 0;
    while (off < len) {
        uint32_t n = (len - off > 65536) ? 65536 : (uint32_t)(len - off);
        for (uint32_t i = 0; i < n; i += 4) {
            uint32_t v = pat(seed, off + i);
            memcpy(buf + i, &v, 4);
        }
        size_t w = 0;
        r = ext4_fwrite(&f, buf, n, &w);
        if (r != 0 || w != n) { fprintf(stderr, "fwrite %s: %d %zu\n", path, r, w); free(buf); return -1; }
        off += n;
    }
    free(buf);
    if ((r = ext4_fclose(&f)) != 0) { fprintf(stderr, "fclose %s: %d\n", path, r); return -1; }
    return 0;
}

static int check_pattern(const char* path, uint64_t len, uint32_t seed) {
    ext4_file f;
    if (ext4_fopen(&f, path, "r") != 0) { fprintf(stderr, "open %s: missing\n", path); return -1; }
    uint8_t* buf = malloc(65536);
    uint64_t off = 0;
    while (off < len) {
        uint32_t n = (len - off > 65536) ? 65536 : (uint32_t)(len - off);
        size_t got = 0;
        if (ext4_fread(&f, buf, n, &got) != 0 || got != n) {
            fprintf(stderr, "read %s at %llu: %zu\n", path, (unsigned long long)off, got);
            free(buf); return -1;
        }
        for (uint32_t i = 0; i < n; i += 4) {
            uint32_t v, want = pat(seed, off + i);
            memcpy(&v, buf + i, 4);
            if (v != want) {
                fprintf(stderr, "pattern mismatch %s at %llu\n", path, (unsigned long long)(off + i));
                free(buf); return -1;
            }
        }
        off += n;
    }
    free(buf);
    ext4_fclose(&f);
    return 0;
}

static int count_dir(const char* path) {
    ext4_dir d;
    if (ext4_dir_open(&d, path) != 0) return -1;
    int n = 0;
    const ext4_direntry* de;
    while ((de = ext4_dir_entry_next(&d)) != NULL) {
        if (!(de->name[0] == '.' && (de->name_length == 1 ||
              (de->name_length == 2 && de->name[1] == '.')))) n++;
    }
    ext4_dir_close(&d);
    return n;
}

static int mount_rw(void) {
    int r = ext4_mount("lw", MP, false);
    if (r != 0) { fprintf(stderr, "ext4_mount: %d\n", r); return -1; }
    return 0;
}

static int do_fill(void) {
    if (mount_rw() != 0) return -1;
    int rc = -1;
    char path[128];
    do {
        if (write_pattern(MP "seq.bin", 8u << 20, 1) != 0) break;
        if (check_pattern(MP "seq.bin", 8u << 20, 1) != 0) break;
        if (write_pattern(MP "large.bin", 40u << 20, 2) != 0) break;
        if (check_pattern(MP "large.bin", 40u << 20, 2) != 0) break;
        if (ext4_dir_mk(MP "dirs") != 0) { fprintf(stderr, "mkdir dirs\n"); break; }
        int ok = 1;
        for (int i = 0; i < 100 && ok; i++) {
            snprintf(path, sizeof(path), MP "dirs/d%03d", i);
            if (ext4_dir_mk(path) != 0) { fprintf(stderr, "mkdir %s\n", path); ok = 0; break; }
            for (int j = 0; j < 10; j++) {
                char f[160];
                snprintf(f, sizeof(f), "%s/f%d.txt", path, j);
                if (write_pattern(f, 1000u + (uint32_t)j * 333, (uint32_t)(i * 10 + j)) != 0) {
                    ok = 0; break;
                }
            }
        }
        if (!ok) break;
        if (count_dir(MP "dirs") != 100) { fprintf(stderr, "dir count %d\n", count_dir(MP "dirs")); break; }
        if (ext4_frename(MP "seq.bin", MP "renamed.bin") != 0) { fprintf(stderr, "rename\n"); break; }
        if (ext4_fremove(MP "large.bin") != 0) { fprintf(stderr, "unlink\n"); break; }
        snprintf(path, sizeof(path), MP "dirs/d042/f3.txt");
        if (ext4_fremove(path) != 0) { fprintf(stderr, "unlink %s\n", path); break; }
        if (check_pattern(MP "renamed.bin", 8u << 20, 1) != 0) break;
        rc = 0;
    } while (0);
    int ur = ext4_umount(MP);
    if (ur != 0) fprintf(stderr, "umount: %d\n", ur);
    return rc;
}

static int do_crash(void) {
    if (mount_rw() != 0) return -1;
    if (ext4_journal_start(MP) != 0) { fprintf(stderr, "journal start\n"); return -1; }
    if (write_pattern(MP "crash.bin", 4u << 20, 7) != 0) return -1;
    if (ext4_dir_mk(MP "crashdir") != 0) { fprintf(stderr, "mkdir\n"); return -1; }
    if (write_pattern(MP "crashdir/x.bin", 3u << 20, 8) != 0) return -1;
    // real crash: no journal stop, no umount, no flush of the writeback cache
    _exit(0);
}

static int do_recover(void) {
    if (mount_rw() != 0) return -1;
    int r = ext4_recover(MP);
    if (r != 0) { fprintf(stderr, "ext4_recover: %d\n", r); ext4_umount(MP); return -1; }
    r = ext4_umount(MP);
    if (r != 0) { fprintf(stderr, "umount after recover: %d\n", r); return -1; }
    printf("recover: ok\n");
    return 0;
}

static int do_verify(void) {
    if (mount_rw() != 0) return -1;
    int rc = 0;
    if (check_pattern(MP "crash.bin", 4u << 20, 7) != 0) rc = -1;
    if (check_pattern(MP "crashdir/x.bin", 3u << 20, 8) != 0) rc = -1;
    if (check_pattern(MP "renamed.bin", 8u << 20, 1) != 0) rc = -1;
    ext4_umount(MP);
    return rc;
}

int main(int argc, char** argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: %s fill|crash|recover|verify IMG\n", argv[0]);
        return 2;
    }
    if (disk_up(argv[2], 1) != 0) return 2;

    int rc;
    if (!strcmp(argv[1], "fill"))         rc = do_fill();
    else if (!strcmp(argv[1], "crash"))   rc = do_crash();
    else if (!strcmp(argv[1], "recover")) rc = do_recover();
    else if (!strcmp(argv[1], "verify"))  rc = do_verify();
    else { fprintf(stderr, "unknown phase %s\n", argv[1]); return 2; }

    if (rc == 0) printf("%s: PASS\n", argv[1]);
    else         printf("%s: FAIL\n", argv[1]);
    return rc == 0 ? 0 : 1;
}
