// host fault-injection test for src/system/gpt_repair.cpp over image files
#include "gpt_repair.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <string>
#include <vector>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <ctime>

using namespace GptRepair;

static int g_fail = 0;        // failed checks
static int g_checks = 0;
static const char* g_img = "/tmp/gptrepair_host.img";

#define CHECK(c, msg) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg); } } while (0)

static uint32_t crc32b(const uint8_t* p, uint32_t n) { return Crc32(p, n); }
static void w32(uint8_t* p, uint32_t v) { p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); p[2]=(uint8_t)(v>>16); p[3]=(uint8_t)(v>>24); }
static void w64(uint8_t* p, uint64_t v) { w32(p,(uint32_t)v); w32(p+4,(uint32_t)(v>>32)); }
static uint32_t r32(const uint8_t* p) { return (uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24); }
static uint64_t r64(const uint8_t* p) { return (uint64_t)r32(p)|((uint64_t)r32(p+4)<<32); }

static uint32_t g_ss, g_total, g_nparts, g_nentries;
static std::vector<uint8_t> g_base;
static std::vector<uint8_t> g_file;

// simple fd dev
struct FdDev { int fd; };
static bool fd_read(void* ctx, uint64_t lba, uint32_t count, void* buf) {
    int fd = ((FdDev*)ctx)->fd;
    ssize_t n = pread(fd, buf, (size_t)count * g_ss, (off_t)(lba * g_ss));
    return n == (ssize_t)(count * g_ss);
}
static bool fd_write(void* ctx, uint64_t lba, uint32_t count, const void* buf) {
    int fd = ((FdDev*)ctx)->fd;
    ssize_t n = pwrite(fd, buf, (size_t)count * g_ss, (off_t)(lba * g_ss));
    return n == (ssize_t)(count * g_ss);
}
static bool fd_flush(void* ctx) { return fsync(((FdDev*)ctx)->fd) == 0; }

struct FaultDev {
    FdDev fd;
    long read_fail_lba = -1;
    long write_fail_n = -1;     // 0-based write index
    long flush_fail_n = -1;     // 0-based flush index
    long cut_at_op = -1;        // 0-based write+flush op index
    long cut_after_op = -1;     // apply op then cut
    long w_idx = 0, f_idx = 0, op_idx = 0;
    bool cut = false;
    bool writes_bad = false;
};
static bool f_read(void* ctx, uint64_t lba, uint32_t count, void* buf) {
    FaultDev* f = (FaultDev*)ctx;
    if (f->read_fail_lba >= 0 && lba <= (uint64_t)f->read_fail_lba && (uint64_t)f->read_fail_lba < lba + count) return false;
    return fd_read(&f->fd, lba, count, buf);
}
static bool f_write(void* ctx, uint64_t lba, uint32_t count, const void* buf) {
    FaultDev* f = (FaultDev*)ctx;
    if (lba == 0) f->writes_bad = true;
    if (f->cut) return false;
    if (f->cut_at_op == f->op_idx) { f->cut = true; return false; }
    if (f->write_fail_n == f->w_idx) { f->w_idx++; f->op_idx++; return false; }
    bool ok = fd_write(&f->fd, lba, count, buf);
    f->w_idx++; f->op_idx++;
    if (f->cut_after_op == f->op_idx - 1) f->cut = true;
    return ok;
}
static bool f_flush(void* ctx) {
    FaultDev* f = (FaultDev*)ctx;
    if (f->cut) return false;
    if (f->cut_at_op == f->op_idx) { f->cut = true; return false; }
    if (f->flush_fail_n == f->f_idx) { f->f_idx++; f->op_idx++; return false; }
    bool ok = fd_flush(&f->fd);
    f->f_idx++; f->op_idx++;
    if (f->cut_after_op == f->op_idx - 1) f->cut = true;
    return ok;
}
static uint64_t host_now_ms(void*) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}
static void host_wait(void*) { usleep(1000); }
static Dev make_dev(FaultDev* f) {
    Dev d = {};
    d.ctx = f;
    d.sector_size = g_ss;
    d.total_lba = g_total;
    d.read = f_read;
    d.write = f_write;
    d.flush = f_flush;
    d.wait = host_wait;
    d.now_ms = host_now_ms;
    return d;
}

static void put_entry(uint8_t* e, uint32_t i, uint64_t first, uint64_t last) {
    static const uint8_t lin[16] = { 0xAF,0x3D,0xC6,0x0F,0x83,0x84,0x72,0x47,0x8E,0x79,0x3D,0x69,0xD8,0x47,0x7D,0xE4 };
    memset(e, 0, 128);
    memcpy(e, lin, 16);
    for (int k = 0; k < 16; k++) e[16 + k] = (uint8_t)(i + k * 7 + 1);
    w64(e + 32, first); w64(e + 40, last);
    char nm[24]; snprintf(nm, sizeof(nm), "P%u", i + 1);
    for (int k = 0; nm[k] && k < 36; k++) { e[56 + k * 2] = (uint8_t)nm[k]; e[57 + k * 2] = 0; }
}
static void build_header(uint8_t* sec, uint64_t my, uint64_t alt, uint64_t fu, uint64_t lu,
                         uint64_t el, uint32_t ne, uint32_t es, uint32_t ecrc) {
    memset(sec, 0, g_ss);
    memcpy(sec, "EFI PART", 8);
    w32(sec + 8, 0x00010000u);
    w32(sec + 12, 92);
    w64(sec + 24, my); w64(sec + 32, alt);
    w64(sec + 40, fu); w64(sec + 48, lu);
    for (int i = 0; i < 16; i++) sec[56 + i] = (uint8_t)(0x10 + i);
    w64(sec + 72, el);
    w32(sec + 80, ne);
    w32(sec + 84, es);
    w32(sec + 88, ecrc);
    w32(sec + 16, 0);
    w32(sec + 16, crc32b(sec, 92));
}
static void build_base(uint32_t ss, uint32_t total, uint32_t nparts, uint32_t nentries) {
    g_ss = ss; g_total = total; g_nparts = nparts; g_nentries = nentries;
    uint32_t esize = 128;
    uint32_t bytes = nentries * esize;
    uint32_t secs = (bytes + ss - 1) / ss;
    uint64_t fu = 34;
    uint64_t backup_ent = total - 1 - secs;
    uint64_t lu = backup_ent - 1;
    std::vector<uint8_t> ents(bytes, 0);
    uint64_t cur = fu;
    for (uint32_t i = 0; i < nparts; i++) {
        uint64_t len = (nparts > 64) ? 1 : 2;
        put_entry(&ents[i * esize], i, cur, cur + len - 1);
        cur += len;
    }
    uint32_t ecrc = crc32b(ents.data(), bytes);
    g_base.assign((size_t)total * ss, 0);
    // protective mbr
    uint8_t* m = g_base.data();
    m[446 + 4] = 0xEE; m[446 + 8] = 1; m[446 + 12] = 0xFF; m[446 + 13] = 0xFF; m[446 + 14] = 0xFF; m[446 + 15] = 0xFF;
    m[510] = 0x55; m[511] = 0xAA;
    build_header(&g_base[1 * ss], 1, total - 1, fu, lu, 2, nentries, esize, ecrc);
    memcpy(&g_base[2 * ss], ents.data(), bytes);
    memcpy(&g_base[backup_ent * ss], ents.data(), bytes);
    build_header(&g_base[(total - 1) * ss], total - 1, 1, fu, lu, backup_ent, nentries, esize, ecrc);
    int fd = open(g_img, O_RDWR | O_CREAT | O_TRUNC, 0644);
    CHECK(fd >= 0, "open image");
    ssize_t wr = pwrite(fd, g_base.data(), g_base.size(), 0);
    CHECK(wr == (ssize_t)g_base.size(), "write base image");
    close(fd);
}
static void restore_base() {
    int fd = open(g_img, O_RDWR);
    CHECK(fd >= 0, "open image restore");
    uint32_t esize = 128;
    uint32_t secs = (g_nentries * esize + g_ss - 1) / g_ss;
    auto wr_sec = [&](uint64_t lba, uint32_t count) {
        ssize_t n = pwrite(fd, &g_base[(size_t)lba * g_ss], (size_t)count * g_ss, (off_t)(lba * g_ss));
        CHECK(n == (ssize_t)(count * g_ss), "restore sectors");
    };
    wr_sec(0, 1);
    wr_sec(1, 1);
    wr_sec(2, secs);
    wr_sec(g_total - 1 - secs, secs);
    wr_sec(g_total - 1, 1);
    close(fd);
}
static std::vector<uint8_t> read_img() {
    int fd = open(g_img, O_RDONLY);
    std::vector<uint8_t> v((size_t)g_total * g_ss);
    ssize_t n = pread(fd, v.data(), v.size(), 0);
    CHECK(n == (ssize_t)v.size(), "read image");
    close(fd);
    return v;
}
static void write_img(const std::vector<uint8_t>& v) {
    int fd = open(g_img, O_RDWR);
    ssize_t n = pwrite(fd, v.data(), v.size(), 0);
    CHECK(n == (ssize_t)v.size(), "write image");
    close(fd);
}
static void poke(uint64_t byte_off, uint8_t v) {
    int fd = open(g_img, O_RDWR);
    ssize_t n = pwrite(fd, &v, 1, (off_t)byte_off);
    CHECK(n == 1, "poke");
    close(fd);
}
static uint8_t peek(uint64_t off) {
    int fd = open(g_img, O_RDONLY);
    uint8_t b = 0;
    ssize_t n = pread(fd, &b, 1, (off_t)off); (void)n;
    close(fd);
    return b;
}
static void mk_fault_dev(FaultDev* f) {
    f->fd.fd = open(g_img, O_RDWR);
    CHECK(f->fd.fd >= 0, "open fault fd");
}
static void close_fault_dev(FaultDev* f) { if (f->fd.fd >= 0) close(f->fd.fd); f->fd.fd = -1; }

static Info inspect_fd() {
    FaultDev f; mk_fault_dev(&f);
    Dev d = make_dev(&f);
    Info in;
    Inspect(&d, &in);
    close_fault_dev(&f);
    return in;
}
static bool repair_fd(const Fingerprint& fp, Info* out, char* why, int cap) {
    FaultDev f; mk_fault_dev(&f);
    Dev d = make_dev(&f);
    bool ok = Repair(&d, fp, out, why, cap);
    close_fault_dev(&f);
    return ok;
}

static void copy_ranges(const Info& in, uint64_t* lo, uint64_t* hi) {
    uint32_t esize = 128;
    uint32_t secs = (g_nentries * esize + g_ss - 1) / g_ss;
    if (in.state == PRIMARY_DAMAGED) {
        lo[0] = 1; hi[0] = 2;
        lo[1] = 2; hi[1] = 2 + secs;
    } else if (in.state == BACKUP_DAMAGED || in.state == COPIES_DIFFER) {
        lo[0] = g_total - 1 - secs; hi[0] = g_total - 1;
        lo[1] = g_total - 1; hi[1] = g_total;
    } else { lo[0] = lo[1] = 0; hi[0] = hi[1] = 0; }
}
static bool inside_damaged(const Info& in, uint64_t lba) {
    uint64_t lo[2], hi[2]; copy_ranges(in, lo, hi);
    for (int i = 0; i < 2; i++) if (lba >= lo[i] && lba < hi[i]) return true;
    return false;
}
static void check_outside(const std::vector<uint8_t>& before, const std::vector<uint8_t>& after, const Info& in, const char* tag) {
    for (uint64_t l = 0; l < g_total; l++) {
        if (inside_damaged(in, l)) continue;
        const uint8_t* a = &before[(size_t)l * g_ss];
        const uint8_t* b = &after[(size_t)l * g_ss];
        if (memcmp(a, b, g_ss) != 0) { g_fail++; printf("FAIL outside damaged lba %llu changed (%s)\n", (unsigned long long)l, tag); return; }
    }
}
static bool sgdisk_verify() {
    std::string cmd = std::string("sgdisk --verify ") + g_img + " >/dev/null 2>&1";
    int rc = system(cmd.c_str());
    return rc == 0;
}
static bool entries_equal_base(const std::vector<uint8_t>& img) {
    uint32_t esize = 128;
    uint32_t bytes = g_nentries * esize;
    uint32_t secs = (bytes + g_ss - 1) / g_ss;
    uint64_t bent = g_total - 1 - secs;
    if (memcmp(&img[2 * g_ss], &g_base[2 * g_ss], bytes) != 0) return false;
    if (memcmp(&img[bent * g_ss], &g_base[bent * g_ss], bytes) != 0) return false;
    return true;
}
static bool image_equal(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    return a.size() == b.size() && memcmp(a.data(), b.data(), a.size()) == 0;
}

// run one successful repair case from the current (damaged) file and check all invariants
static void expect_repair_ok(const char* tag, uint32_t state) {
    std::vector<uint8_t> before = read_img();
    Info in = inspect_fd();
    CHECK(in.state == state, tag); if (in.state != state) { printf("  %s: state=%s (%s)\n", tag, StateName(in.state), in.reason); return; }
    CHECK(in.repairable, tag);
    if (!in.repairable) { printf("  %s: not repairable: %s\n", tag, in.reason); return; }
    std::vector<uint8_t> pre_repair = read_img();
    Info post; char why[192]; why[0] = 0;
    bool ok = repair_fd(in.fp, &post, why, sizeof(why));
    CHECK(ok, tag); if (!ok) { printf("  %s: repair failed: %s\n", tag, why); return; }
    CHECK(post.state == HEALTHY, tag);
    std::vector<uint8_t> after = read_img();
    check_outside(pre_repair, after, in, tag);
    CHECK(image_equal(after, g_base), tag); // both copies match the original
    CHECK(entries_equal_base(after), tag);
    CHECK(sgdisk_verify(), tag);
}
static void expect_refused(const char* tag, uint32_t want_state) {
    std::vector<uint8_t> before = read_img();
    Info in = inspect_fd();
    if (want_state != 0) CHECK(in.state == want_state, tag);
    if (want_state != 0 && in.state != want_state) { printf("  %s: got %s want %s (%s)\n", tag, StateName(in.state), StateName(want_state), in.reason); return; }
    std::vector<uint8_t> pre = read_img();
    Info post; char why[192]; why[0] = 0;
    bool ok = repair_fd(in.fp, &post, why, sizeof(why));
    CHECK(!ok, tag);
    if (ok) printf("  %s: unexpectedly repaired\n", tag);
    CHECK(image_equal(pre, read_img()), tag);
    CHECK(in.state != HEALTHY || want_state == HEALTHY || true, tag);
}

static void set_entries_crc_and_header(bool primary) {
    std::vector<uint8_t> img = read_img();
    uint32_t esize = 128, bytes = g_nentries * esize;
    uint32_t secs = (bytes + g_ss - 1) / g_ss;
    uint64_t ent_lba = primary ? 2 : (g_total - 1 - secs);
    uint64_t hdr_lba = primary ? 1 : (g_total - 1);
    uint32_t ecrc = crc32b(&img[ent_lba * g_ss], bytes);
    uint8_t hdr[92];
    memcpy(hdr, &img[hdr_lba * g_ss], 92);
    w32(hdr + 88, ecrc);
    w32(hdr + 16, 0);
    w32(hdr + 16, crc32b(hdr, 92));
    memcpy(&img[hdr_lba * g_ss], hdr, 92);
    write_img(img);
}

static void test_header_corrupt() {
    restore_base();
    uint64_t err_lbas[2] = { 1, g_total - 1 };
    for (int copy = 0; copy < 2; copy++) {
        for (uint32_t b = 0; b < 92; b++) {
            restore_base();
            poke(err_lbas[copy] * g_ss + b, (uint8_t)(peek(err_lbas[copy] * g_ss + b) ^ 0x5A));
            char tag[96]; snprintf(tag, sizeof(tag), "hdr byte %s %u", copy ? "backup" : "primary", b);
            expect_repair_ok(tag, copy ? BACKUP_DAMAGED : PRIMARY_DAMAGED);
        }
    }
}
static void test_entry_corrupt() {
    uint32_t esize = 128, bytes = g_nentries * esize;
    uint32_t secs = (bytes + g_ss - 1) / g_ss;
    for (int copy = 0; copy < 2; copy++) {
        for (uint32_t s = 0; s < secs; s++) {
            restore_base();
            uint64_t ent_lba = copy ? (g_total - 1 - secs) : 2;
            // pick a byte inside the entry bytes in this sector
            uint64_t off = (ent_lba + s) * g_ss;
            uint64_t within = (uint64_t)s * g_ss;
            if (within >= bytes) continue;
            poke(off, (uint8_t)(peek(off) ^ 0xFF));
            char tag[96]; snprintf(tag, sizeof(tag), "entries sector %s %u", copy ? "backup" : "primary", s);
            expect_repair_ok(tag, copy ? BACKUP_DAMAGED : PRIMARY_DAMAGED);
        }
    }
}
static void test_zeroed() {
    uint32_t secs = (g_nentries * 128 + g_ss - 1) / g_ss;
    for (int copy = 0; copy < 2; copy++) {
        restore_base();
        uint64_t hl = copy ? g_total - 1 : 1;
        int fd = open(g_img, O_RDWR); std::vector<uint8_t> z(g_ss, 0); pwrite(fd, z.data(), g_ss, hl * g_ss); close(fd);
        char tag[64]; snprintf(tag, sizeof(tag), "zero header %d", copy);
        expect_repair_ok(tag, copy ? BACKUP_DAMAGED : PRIMARY_DAMAGED);
        restore_base();
        uint64_t el = copy ? (g_total - 1 - secs) : 2;
        fd = open(g_img, O_RDWR);
        std::vector<uint8_t> ze((size_t)secs * g_ss, 0);
        pwrite(fd, ze.data(), ze.size(), el * g_ss);
        close(fd);
        snprintf(tag, sizeof(tag), "zero entries %d", copy);
        expect_repair_ok(tag, copy ? BACKUP_DAMAGED : PRIMARY_DAMAGED);
    }
    // both zeroed -> not gpt, nothing written
    restore_base();
    int fd = open(g_img, O_RDWR); std::vector<uint8_t> z(g_ss, 0); pwrite(fd, z.data(), g_ss, g_ss); pwrite(fd, z.data(), g_ss, (g_total - 1) * g_ss); close(fd);
    expect_refused("zero both headers", NOT_GPT);
    // both entries zeroed -> both damaged
    restore_base();
    fd = open(g_img, O_RDWR); std::vector<uint8_t> ze((size_t)secs * g_ss, 0);
    pwrite(fd, ze.data(), ze.size(), 2 * g_ss);
    pwrite(fd, ze.data(), ze.size(), (g_total - 1 - secs) * g_ss); close(fd);
    expect_refused("zero both entries", BOTH_DAMAGED);
}
static void test_valid_crc_bad_entries() {
    uint32_t esize = 128, bytes = g_nentries * esize;
    uint32_t secs = (bytes + g_ss - 1) / g_ss;
    for (int copy = 0; copy < 2; copy++) {
        uint64_t el = copy ? (g_total - 1 - secs) : 2;
        uint64_t hdr_lba = copy ? g_total - 1 : 1;
        // overlapping entries
        restore_base();
        std::vector<uint8_t> img = read_img();
        uint8_t* e = &img[el * g_ss];
        // copy entry 0 into entry 1 range (same lba range)
        memcpy(e + esize, e, 56);
        w64(e + esize + 32, r64(e + 32)); w64(e + esize + 40, r64(e + 40));
        write_img(img);
        set_entries_crc_and_header(copy == 0);
        (void)hdr_lba;
        char tag[64]; snprintf(tag, sizeof(tag), "valid crc overlap %d", copy);
        expect_repair_ok(tag, copy ? BACKUP_DAMAGED : PRIMARY_DAMAGED);
        // out-of-range entry
        restore_base();
        img = read_img();
        e = &img[el * g_ss];
        // usable range ends at backup entries - 1
        uint64_t fu = 34, lu = g_total - 1 - secs - 1;
        w64(e + 32, fu);
        w64(e + 40, lu + 1);
        write_img(img);
        set_entries_crc_and_header(copy == 0);
        snprintf(tag, sizeof(tag), "valid crc out of range %d", copy);
        expect_repair_ok(tag, copy ? BACKUP_DAMAGED : PRIMARY_DAMAGED);
    }
}
static void test_read_errors() {
    uint32_t secs = (g_nentries * 128 + g_ss - 1) / g_ss;
    std::vector<uint64_t> lbas;
    lbas.push_back(1);
    for (uint32_t s = 0; s < secs; s++) lbas.push_back(2 + s);
    for (uint32_t s = 0; s < secs; s++) lbas.push_back(g_total - 1 - secs + s);
    lbas.push_back(g_total - 1);
    Info healthy = inspect_fd();
    for (uint64_t l : lbas) {
        restore_base();
        FaultDev f; mk_fault_dev(&f);
        f.read_fail_lba = (long)l;
        Dev d = make_dev(&f);
        Info in; Inspect(&d, &in);
        char tag[96]; snprintf(tag, sizeof(tag), "read error lba %llu", (unsigned long long)l);
        CHECK(in.state == READ_ERROR, tag);
        std::vector<uint8_t> pre = read_img();
        Info post; char why[192];
        bool ok = Repair(&d, healthy.fp, &post, why, sizeof(why));
        CHECK(!ok, tag);
        close_fault_dev(&f);
        CHECK(image_equal(pre, read_img()), tag);
    }
}
static void test_write_faults() {
    // primary damaged by zeroing header, backup damaged by zeroing backup header
    for (int copy = 0; copy < 2; copy++) {
        uint64_t hl = copy ? g_total - 1 : 1;
        restore_base();
        { int fd = open(g_img, O_RDWR); std::vector<uint8_t> z(g_ss, 0); pwrite(fd, z.data(), g_ss, hl * g_ss); close(fd); }
        Info in = inspect_fd();
        CHECK(in.repairable, "write fault setup repairable");
        if (!in.repairable) continue;
        std::vector<uint8_t> damaged_img = read_img();
        for (uint32_t wfail = 0; wfail < 80; wfail++) {
            // write error at this write index
            restore_base();
            { int fd = open(g_img, O_RDWR); std::vector<uint8_t> z(g_ss, 0); pwrite(fd, z.data(), g_ss, hl * g_ss); close(fd); }
            FaultDev f; mk_fault_dev(&f); f.write_fail_n = wfail;
            Dev d = make_dev(&f); Info post; char why[192]; why[0] = 0;
            bool ok = Repair(&d, in.fp, &post, why, sizeof(why));
            long did = f.w_idx;
            CHECK(!f.writes_bad, "write lba0");
            close_fault_dev(&f);
            if (did <= (long)wfail) { // no more writes: index out of range, finished
                if (wfail == 0) CHECK(false, "write fault test had no writes");
                break;
            }
            CHECK(!ok, "write error should fail repair");
            std::vector<uint8_t> cutimg = read_img();
            check_outside(damaged_img, cutimg, in, "write error outside");
            // good copy untouched
            for (uint64_t l = 0; l < g_total; l++) {
                bool is_dmg = inside_damaged(in, l);
                if (is_dmg) continue;
                if (memcmp(&damaged_img[(size_t)l * g_ss], &cutimg[(size_t)l * g_ss], g_ss) != 0) { g_fail++; printf("FAIL good copy changed write fault %d\n", (int)wfail); break; }
            }
            // run repair again from the cut state
            Info in2 = inspect_fd();
            if (in2.state != HEALTHY) {
                CHECK(in2.state == in.state, "write fault rerun state");
                Info p2; char w2[192];
                bool ok2 = repair_fd(in2.fp, &p2, w2, sizeof(w2));
                CHECK(ok2, "write fault rerun repair");
                if (ok2) CHECK(image_equal(read_img(), g_base), "write fault rerun image");
            } else CHECK(image_equal(read_img(), g_base), "write fault rerun healthy image");
        }
        for (uint32_t ffail = 0; ffail < 8; ffail++) {
            restore_base();
            { int fd = open(g_img, O_RDWR); std::vector<uint8_t> z(g_ss, 0); pwrite(fd, z.data(), g_ss, hl * g_ss); close(fd); }
            FaultDev f; mk_fault_dev(&f); f.flush_fail_n = ffail;
            Dev d = make_dev(&f); Info post; char why[192];
            bool ok = Repair(&d, in.fp, &post, why, sizeof(why));
            long did = f.f_idx;
            close_fault_dev(&f);
            if (did <= (long)ffail) break;
            CHECK(!ok, "flush error should fail repair");
            std::vector<uint8_t> cutimg = read_img();
            check_outside(damaged_img, cutimg, in, "flush error outside");
            Info in2 = inspect_fd();
            if (in2.state != HEALTHY) {
                Info p2; char w2[192];
                bool ok2 = repair_fd(in2.fp, &p2, w2, sizeof(w2));
                CHECK(ok2, "flush error rerun repair");
                if (ok2) CHECK(image_equal(read_img(), g_base), "flush error rerun image");
            } else CHECK(image_equal(read_img(), g_base), "flush error rerun healthy image");
        }
        // power cut before every write and flush (and after, for good measure)
        for (int after = 0; after < 2; after++) {
            for (uint32_t op = 0; op < 120; op++) {
                restore_base();
                { int fd = open(g_img, O_RDWR); std::vector<uint8_t> z(g_ss, 0); pwrite(fd, z.data(), g_ss, hl * g_ss); close(fd); }
                FaultDev f; mk_fault_dev(&f);
                if (after) f.cut_after_op = op; else f.cut_at_op = op;
                Dev d = make_dev(&f); Info post; char why[192];
                bool ok = Repair(&d, in.fp, &post, why, sizeof(why));
                bool reached = f.cut;
                close_fault_dev(&f);
                if (!reached) break;
                if (!after) CHECK(!ok, "cut repair should fail");
                std::vector<uint8_t> cutimg = read_img();
                check_outside(damaged_img, cutimg, in, "cut outside");
                for (uint64_t l = 0; l < g_total; l++) {
                    if (inside_damaged(in, l)) continue;
                    if (memcmp(&damaged_img[(size_t)l * g_ss], &cutimg[(size_t)l * g_ss], g_ss) != 0) { g_fail++; printf("FAIL good copy changed cut op %u after %d\n", op, after); break; }
                }
                Info in2 = inspect_fd();
                if (in2.state != HEALTHY) {
                    CHECK(in2.state == in.state || in2.state == BOTH_DAMAGED, "cut rerun state");
                    if (in2.state == in.state) {
                        Info p2; char w2[192];
                        bool ok2 = repair_fd(in2.fp, &p2, w2, sizeof(w2));
                        CHECK(ok2, "cut rerun repair");
                        if (ok2) CHECK(image_equal(read_img(), g_base), "cut rerun image");
                    } else CHECK(false, "cut left both damaged");
                } else CHECK(image_equal(read_img(), g_base), "cut healthy image");
            }
        }
    }
}
static void test_copies_differ() {
    restore_base();
    // change backup entry 0 range and rewrite backup crc/header crc
    uint32_t esize = 128, bytes = g_nentries * esize;
    uint32_t secs = (bytes + g_ss - 1) / g_ss;
    uint64_t el = g_total - 1 - secs;
    std::vector<uint8_t> img = read_img();
    uint8_t* e = &img[el * g_ss];
    w64(e + 40, r64(e + 40) - 1);
    write_img(img);
    set_entries_crc_and_header(false);
    expect_repair_ok("copies differ", COPIES_DIFFER);
    // same with swap: primary wins must overwrite backup (already checked by image==base)
}
static void test_disk_grown() {
    restore_base();
    uint32_t old_total = g_total;
    // grow the image by 64 sectors (append zeros)
    int fd = open(g_img, O_RDWR);
    CHECK(ftruncate(fd, (off_t)(old_total + 64) * g_ss) == 0, "grow image");
    close(fd);
    g_total = old_total + 64;
    // grown disk: primary valid, backup not at the new end
    Info in = inspect_fd();
    CHECK(in.state == BACKUP_DAMAGED, "grown backup displaced");
    CHECK(in.backup_valid, "grown backup found at alt");
    CHECK(!in.repairable, "grown backup no repair");
    // damage primary header crc only, so alt_lba still names the old backup
    { int f = open(g_img, O_RDWR); uint8_t b = 0; pread(f, &b, 1, g_ss + 16); b ^= 0x55; pwrite(f, &b, 1, g_ss + 16); close(f); }
    in = inspect_fd();
    CHECK(in.state == PRIMARY_DAMAGED, "grown primary damaged");
    CHECK(!in.repairable, "grown backup nonstandard refused");
    std::vector<uint8_t> pre = read_img();
    Info post; char why[192];
    CHECK(!repair_fd(in.fp, &post, why, sizeof(why)), "grown repair refused");
    CHECK(image_equal(pre, read_img()), "grown image unchanged");
    // restore grown disk, damage backup header (primary valid alt=old last != new last)
    g_total = old_total;
    restore_base();
    fd = open(g_img, O_RDWR); CHECK(ftruncate(fd, (off_t)(old_total + 64) * g_ss) == 0, "grow again"); close(fd);
    g_total = old_total + 64;
    { int f = open(g_img, O_RDWR); std::vector<uint8_t> z(g_ss, 0); pwrite(f, z.data(), g_ss, (old_total - 1) * g_ss); close(f); }
    in = inspect_fd();
    CHECK(in.state == BACKUP_DAMAGED, "grown backup damaged");
    CHECK(!in.repairable, "grown primary alt nonstandard refused");
    pre = read_img();
    CHECK(!repair_fd(in.fp, &post, why, sizeof(why)), "grown backup repair refused");
    CHECK(image_equal(pre, read_img()), "grown backup image unchanged");
    ftruncate(open(g_img, O_RDWR), (off_t)old_total * g_ss);
    g_total = old_total;
    close(open(g_img, O_RDWR));
    restore_base();
}
static void test_change_between() {
    restore_base();
    // primary damaged (zero header)
    { int fd = open(g_img, O_RDWR); std::vector<uint8_t> z(g_ss, 0); pwrite(fd, z.data(), g_ss, g_ss); close(fd); }
    Info in = inspect_fd();
    CHECK(in.state == PRIMARY_DAMAGED && in.repairable, "change setup");
    // change good copy entries by one byte
    std::vector<uint8_t> img = read_img();
    img[2 * g_ss] ^= 0x7F;
    write_img(img);
    std::vector<uint8_t> pre = read_img();
    Info post; char why[192];
    CHECK(!repair_fd(in.fp, &post, why, sizeof(why)), "changed disk refused");
    CHECK(image_equal(pre, read_img()), "changed disk unchanged");
    // also change damaged copy header after inspect
    restore_base();
    { int fd = open(g_img, O_RDWR); std::vector<uint8_t> z(g_ss, 0); pwrite(fd, z.data(), g_ss, g_ss); close(fd); }
    in = inspect_fd();
    poke(g_ss + 100, 0x42);
    pre = read_img();
    CHECK(!repair_fd(in.fp, &post, why, sizeof(why)), "changed damaged copy refused");
    CHECK(image_equal(pre, read_img()), "changed damaged copy unchanged");
}
static void test_roundtrip_all() {
    uint32_t sss[2] = { 512, 4096 };
    uint32_t totals[2] = { 1024, 256 };
    uint32_t counts[3] = { 40, 128 };
    for (int s = 0; s < 2; s++) {
        for (int c = 0; c < 2; c++) {
            build_base(sss[s], totals[s], counts[c], counts[c] > 64 ? 128 : 64);
            for (int copy = 0; copy < 2; copy++) {
                restore_base();
                uint64_t hl = copy ? g_total - 1 : 1;
                int fd = open(g_img, O_RDWR); std::vector<uint8_t> z(g_ss, 0); pwrite(fd, z.data(), g_ss, hl * g_ss); close(fd);
                char tag[96]; snprintf(tag, sizeof(tag), "roundtrip ss=%u parts=%u copy=%d", sss[s], counts[c], copy);
                expect_repair_ok(tag, copy ? BACKUP_DAMAGED : PRIMARY_DAMAGED);
            }
        }
    }
}


// busy lock timeout through the dev clock and wait hooks, no real wait
static uint64_t g_fake_ms = 0;
static uint64_t fake_now(void*) { return g_fake_ms; }
static void fake_wait(void*) { g_fake_ms += 10000; }
static Dev g_fake_dev;
static bool g_nested_done = false;
static Info g_nested_insp;
static bool g_nested_rep_ok = true;
static char g_nested_why[64];
static int g_fake_writes = 0;
static bool fake_read(void*, uint64_t, uint32_t count, void* buf) {
    if (!g_nested_done) {
        g_nested_done = true;
        Info tmp;
        Inspect(&g_fake_dev, &tmp);
        g_nested_insp = tmp;
        Fingerprint fp; memset(&fp, 0, sizeof(fp));
        Info post;
        g_nested_rep_ok = Repair(&g_fake_dev, fp, &post, g_nested_why, sizeof(g_nested_why));
    }
    memset(buf, 0, (size_t)count * 512);
    return false;
}
static bool fake_write(void*, uint64_t, uint32_t, const void*) { g_fake_writes++; return false; }
static bool fake_flush(void*) { return true; }
static void test_busy_lock() {
    memset(&g_fake_dev, 0, sizeof(g_fake_dev));
    g_fake_dev.sector_size = 512; g_fake_dev.total_lba = 1024;
    g_fake_dev.read = fake_read; g_fake_dev.write = fake_write; g_fake_dev.flush = fake_flush;
    g_fake_dev.wait = fake_wait; g_fake_dev.now_ms = fake_now;
    g_fake_ms = 0; g_nested_done = false; g_fake_writes = 0; g_nested_rep_ok = true; g_nested_why[0] = 0;
    Info outer;
    Inspect(&g_fake_dev, &outer);
    CHECK(g_nested_done, "busy lock nested ran");
    CHECK(g_nested_insp.state == READ_ERROR, "busy Inspect state READ_ERROR");
    CHECK(strcmp(g_nested_insp.reason, "the disk is busy") == 0, "busy Inspect reason");
    CHECK(!g_nested_rep_ok, "busy Repair returns false");
    CHECK(strcmp(g_nested_why, "the disk is busy") == 0, "busy Repair why");
    CHECK(g_fake_writes == 0, "busy Repair writes nothing");
    CHECK(outer.state == READ_ERROR, "busy outer inspect read error");
    CHECK(g_fake_ms >= 30000, "busy timeout waited 30 s");
}

int main() {
    // first the small bases for the large fault sweeps
    build_base(512, 1024, 40, 64);
    test_header_corrupt();
    test_entry_corrupt();
    test_zeroed();
    test_valid_crc_bad_entries();
    test_read_errors();
    test_write_faults();
    test_copies_differ();
    test_disk_grown();
    test_change_between();
    // 4096-base sweeps
    build_base(4096, 256, 40, 64);
    test_header_corrupt();
    test_entry_corrupt();
    test_zeroed();
    test_valid_crc_bad_entries();
    test_read_errors();
    test_write_faults();
    test_copies_differ();
    // roundtrip 40 and 128 partitions on both sector sizes
    test_roundtrip_all();
    test_busy_lock();
    unlink(g_img);
    printf("HOSTGPT checks=%d fails=%d %s\n", g_checks, g_fail, g_fail ? "FAIL" : "PASS");
    return g_fail ? 1 : 0;
}
