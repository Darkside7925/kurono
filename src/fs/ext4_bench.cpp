#include "ext4_bench.h"
#include "../linux/ext4.h"
#include "../drivers/serial.h"
#include "../drivers/cpu_detect.h"
#include "../kernel/pmm.h"
#include "../kernel/heap.h"

// ext4_bench times 32 MB sequential I/O, 512 small files, a directory listing and
// 4 KB appends, then removes everything. each phase also reports the block device cost.

namespace {
    uint64_t rdtsc() {
        uint32_t lo, hi;
        __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
        return ((uint64_t)hi << 32) | lo;
    }
    uint64_t tsc_hz() {
        uint64_t f = CPUDetect::GetInfo().frequency.tsc_frequency;
        return f >= 1000000ull ? f : 1000000000ull;   // 1 GHz fallback if uncalibrated
    }

    //  "<label>: <whole>.<frac3> <unit>" from a fixed-point value scaled x1000.
    void log_fixed3(const char* label, uint64_t val_x1000, const char* unit) {
        SerialLogger::Log(label);
        SerialLogger::LogDec((int)(val_x1000 / 1000));
        SerialLogger::Log(".");
        int frac = (int)(val_x1000 % 1000);
        if (frac < 100) SerialLogger::Log("0");
        if (frac < 10)  SerialLogger::Log("0");
        SerialLogger::LogDec(frac);
        SerialLogger::Log(" "); SerialLogger::Log(unit); SerialLogger::Log("\r\n");
    }

    uint64_t mbps_x1000(uint64_t bytes, uint64_t cycles, uint64_t hz) {
        if (!cycles) cycles = 1;
        uint64_t per_us = hz / 1000000ull ? hz / 1000000ull : 1;
        uint64_t us = cycles / per_us;
        if (!us) us = 1;
        return (bytes * 1000ull) / us;
    }
    uint64_t ms_x1000(uint64_t cycles, uint64_t hz) {
        uint64_t per_ms = hz / 1000ull ? hz / 1000ull : 1;
        return (cycles * 1000ull) / per_ms;
    }
    uint64_t us_of(uint64_t cycles, uint64_t hz) {
        uint64_t per_us = hz / 1000000ull ? hz / 1000000ull : 1;
        return cycles / per_us;
    }
    uint64_t ops_per_s(uint64_t ops, uint64_t cycles, uint64_t hz) {
        if (!cycles) cycles = 1;
        return (ops * hz) / cycles;
    }

    //  device accounting (fed by the runner's block callbacks)
    struct DevCnt { uint64_t rc, rb, rcy, wc, wb, wcy, rmw; };
    DevCnt g_dev = {0, 0, 0, 0, 0, 0, 0};
    DevCnt g_mark;
    uint64_t g_mark_t0;
    void mark() {
        g_mark = g_dev;   // the runner holds its device lock while it counts; a torn snapshot is a few calls off at most
        g_mark_t0 = rdtsc();
    }
    void dev_report_pfx(const char* pfx, const char* phase, uint64_t hz) {
        uint64_t t1 = rdtsc();
        DevCnt d = g_dev;
        uint64_t wall = t1 - g_mark_t0;
        uint64_t dev_cy = (d.rcy - g_mark.rcy) + (d.wcy - g_mark.wcy);
        SerialLogger::Log(pfx); SerialLogger::Log("dev "); SerialLogger::Log(phase);
        SerialLogger::Log(": rd="); SerialLogger::LogDec((int)(d.rc - g_mark.rc));
        SerialLogger::Log("/"); SerialLogger::LogDec((int)((d.rb - g_mark.rb) / 1024)); SerialLogger::Log("KB/");
        SerialLogger::LogDec((int)us_of(d.rcy - g_mark.rcy, hz)); SerialLogger::Log("us");
        SerialLogger::Log(" wr="); SerialLogger::LogDec((int)(d.wc - g_mark.wc));
        SerialLogger::Log("/"); SerialLogger::LogDec((int)((d.wb - g_mark.wb) / 1024)); SerialLogger::Log("KB/");
        SerialLogger::LogDec((int)us_of(d.wcy - g_mark.wcy, hz)); SerialLogger::Log("us");
        SerialLogger::Log(" rmw="); SerialLogger::LogDec((int)(d.rmw - g_mark.rmw));
        SerialLogger::Log(" wall="); SerialLogger::LogDec((int)us_of(wall, hz));
        SerialLogger::Log("us dev%="); SerialLogger::LogDec(wall ? (int)(dev_cy * 100 / wall) : 0);
        SerialLogger::Log("\r\n");
    }
    void dev_report(const char* phase, uint64_t hz) { dev_report_pfx("[EXT4BENCH] ", phase, hz); }

    void name_n(char* path, const char* pre, int v) {
        int p = 0;
        for (int k = 0; pre[k]; k++) path[p++] = pre[k];
        char d[8]; int dl = 0; if (v == 0) d[dl++] = '0';
        while (v) { d[dl++] = (char)('0' + v % 10); v /= 10; }
        for (int k = dl - 1; k >= 0; k--) path[p++] = d[k];
        path[p] = 0;
    }
}

void Ext4Bench::DevAccount(bool write, uint32_t len, bool rmw, uint64_t cycles) {
    if (write) { g_dev.wc++; g_dev.wb += len; g_dev.wcy += cycles; }
    else       { g_dev.rc++; g_dev.rb += len; g_dev.rcy += cycles; }
    if (rmw) g_dev.rmw++;
}

void Ext4Bench::DevMark() { mark(); }
void Ext4Bench::DevReport(const char* phase) { dev_report_pfx("[EXT4UBENCH] ", phase, tsc_hz()); }

//  raw device throughput under seq.bin's first extent: read it, then write the
//  same bytes back (the file's contents never change), in `chunk` sized calls.
//
static void raw_pass(uint64_t off, uint32_t len, uint8_t* buf, uint32_t chunk, bool write, uint64_t hz) {
    uint64_t t0 = rdtsc();
    uint32_t done = 0;
    bool ok = true;
    while (done < len && ok) {
        uint32_t n = len - done < chunk ? len - done : chunk;
        ok = Ext4::BenchDevIo(write, off + done, n, buf + done) == 0;
        done += n;
    }
    uint64_t t1 = rdtsc();
    SerialLogger::Log(write ? "[EXT4BENCH] raw write " : "[EXT4BENCH] raw read ");
    SerialLogger::LogDec((int)(chunk / 1024)); SerialLogger::Log("K chunks");
    if (!ok) { SerialLogger::Log(": FAIL\r\n"); return; }
    log_fixed3(": ", mbps_x1000(len, t1 - t0, hz), "MB/s");
}

bool Ext4Bench::Run() {
    if (!Ext4::IsMounted()) {
        SerialLogger::Log("[EXT4BENCH] FAIL: no ext4 volume mounted\r\n");
        return false;
    }
    if (Ext4::IsReadOnlyForced()) {
        SerialLogger::Log("[EXT4BENCH] FAIL: the volume is read-only (unclean journal not replayed)\r\n");
        return false;
    }
    uint64_t hz = tsc_hz();
    SerialLogger::Log("[EXT4BENCH] begin (tsc hz=");
    SerialLogger::LogDec((int)(hz / 1000000ull)); SerialLogger::Log(" MHz, blksz=");
    SerialLogger::LogDec((int)Ext4::BlockSize());
    SerialLogger::Log(" bytes, volume="); SerialLogger::Log(Ext4::VolumeName() ? Ext4::VolumeName() : "(unnamed)");
    SerialLogger::Log(")\r\n");

    const char* dir = "/e4bench";
    Ext4::Rmdir(dir);   // a previous aborted run may have left it
    mark();
    if (Ext4::Mkdir(dir, 0755) != 0) {
        SerialLogger::Log("[EXT4BENCH] FAIL: mkdir "); SerialLogger::Log(dir); SerialLogger::Log("\r\n");
        return false;
    }
    dev_report("mkdir", hz);

    const uint32_t SEQ_BYTES = 32u * 1024u * 1024u;
    uint8_t* payload = (uint8_t*)KernelHeap::Alloc(SEQ_BYTES);
    uint8_t* rbuf = (uint8_t*)KernelHeap::Alloc(SEQ_BYTES);
    if (!payload || !rbuf) {
        SerialLogger::Log("[EXT4BENCH] FAIL: alloc payload\r\n");
        if (payload) KernelHeap::Free(payload);
        if (rbuf) KernelHeap::Free(rbuf);
        Ext4::Rmdir(dir);
        return false;
    }
    for (uint32_t i = 0; i < SEQ_BYTES; i++) payload[i] = (uint8_t)(i * 2654435761u >> 24);

    // sequential write: one large contiguous file, one WriteFile call
    mark();
    uint64_t w0 = rdtsc();
    int wr = Ext4::WriteFile("/e4bench/seq.bin", payload, SEQ_BYTES);
    uint64_t w1 = rdtsc();
    if (wr != (int)SEQ_BYTES) {
        SerialLogger::Log("[EXT4BENCH] FAIL: seq write rc="); SerialLogger::LogDec(wr); SerialLogger::Log("\r\n");
        KernelHeap::Free(payload); KernelHeap::Free(rbuf);
        Ext4::Rmdir(dir);
        return false;
    }
    log_fixed3("[EXT4BENCH] seq write: ", mbps_x1000(SEQ_BYTES, w1 - w0, hz), "MB/s");
    dev_report("seq write", hz);

    // read the file in order and verify what comes back.
    mark();
    uint64_t r0 = rdtsc();
    int got = Ext4::ReadWholeFile("/e4bench/seq.bin", rbuf, SEQ_BYTES);
    uint64_t r1 = rdtsc();
    bool verify = (got == (int)SEQ_BYTES);
    if (verify) for (uint32_t i = 0; i < SEQ_BYTES; i++) if (rbuf[i] != payload[i]) { verify = false; break; }
    log_fixed3("[EXT4BENCH] seq read: ", mbps_x1000(SEQ_BYTES, r1 - r0, hz), "MB/s");
    dev_report("seq read", hz);
    SerialLogger::Log("[EXT4BENCH] seq read verify="); SerialLogger::Log(verify ? "OK" : "MISMATCH");
    SerialLogger::Log("\r\n");

    // the raw device under the same file: what the block layer gives with no ext4 at all
    {
        uint64_t roff = 0; uint32_t rlen = 0;
        if (Ext4::BenchFileRun("/e4bench/seq.bin", &roff, &rlen) == 0) {
            if (rlen > SEQ_BYTES) rlen = SEQ_BYTES;
            SerialLogger::Log("[EXT4BENCH] raw extent: "); SerialLogger::LogDec((int)(rlen / 1024));
            SerialLogger::Log(" KB at volume block "); SerialLogger::LogDec((int)(roff / Ext4::BlockSize()));
            SerialLogger::Log("\r\n");
            static const uint32_t chunks[3] = { 64u * 1024u, 1024u * 1024u, 8u * 1024u * 1024u };
            for (int c = 0; c < 3; c++) raw_pass(roff, rlen, rbuf, chunks[c], false, hz);
            for (int c = 0; c < 3; c++) raw_pass(roff, rlen, payload, chunks[c], true, hz);
            // 4 KB random reads / writes inside the extent (writes put back the file's own bytes)
            const uint32_t nblk = rlen / 4096u;
            uint32_t rng = 0x9E3779B9u;
            const int RN = 2000, WN = 500;
            bool ok = true;
            uint64_t q0 = rdtsc();
            for (int i = 0; i < RN && ok && nblk; i++) {
                rng = rng * 1103515245u + 12345u;
                uint32_t b = (rng >> 8) % nblk;
                ok = Ext4::BenchDevIo(false, roff + (uint64_t)b * 4096u, 4096u, rbuf + (uint64_t)b * 4096u) == 0;
            }
            uint64_t q1 = rdtsc();
            SerialLogger::Log("[EXT4BENCH] raw 4K random read: "); SerialLogger::LogDec((int)ops_per_s(RN, q1 - q0, hz));
            SerialLogger::Log(ok ? " IOPS\r\n" : " IOPS (FAIL)\r\n");
            q0 = rdtsc();
            for (int i = 0; i < WN && ok && nblk; i++) {
                rng = rng * 1103515245u + 12345u;
                uint32_t b = (rng >> 8) % nblk;
                ok = Ext4::BenchDevIo(true, roff + (uint64_t)b * 4096u, 4096u, payload + (uint64_t)b * 4096u) == 0;
            }
            q1 = rdtsc();
            SerialLogger::Log("[EXT4BENCH] raw 4K random write: "); SerialLogger::LogDec((int)ops_per_s(WN, q1 - q0, hz));
            SerialLogger::Log(ok ? " IOPS\r\n" : " IOPS (FAIL)\r\n");
            // the raw writes put the same bytes back: prove it through ext4
            for (uint32_t i = 0; i < SEQ_BYTES; i++) rbuf[i] = 0;
            got = Ext4::ReadWholeFile("/e4bench/seq.bin", rbuf, SEQ_BYTES);
            bool v2 = (got == (int)SEQ_BYTES);
            if (v2) for (uint32_t i = 0; i < SEQ_BYTES; i++) if (rbuf[i] != payload[i]) { v2 = false; break; }
            SerialLogger::Log("[EXT4BENCH] raw rewrite verify="); SerialLogger::Log(v2 ? "OK\r\n" : "MISMATCH\r\n");
            verify = verify && v2;
        } else {
            SerialLogger::Log("[EXT4BENCH] raw extent: none (not an extent file)\r\n");
        }
    }

    // the same 32 MB through an fd in 1 MiB writes and 128 KiB reads: the shape a syscall
    // writer/reader has (ls_fs hands ext4 one kernel buffer per call)
    {
        const char* p2 = "/e4bench/fd.bin";
        bool okc = Ext4::CreateFile(p2, 0644) == 0;
        int fd = okc ? Ext4::Open(p2, 3) : -1;
        if (fd >= 0) {
            mark();
            uint64_t a0 = rdtsc();
            uint32_t done = 0;
            while (done < SEQ_BYTES) {
                int n = Ext4::Write(fd, payload + done, 1024u * 1024u);
                if (n <= 0) break;
                done += (uint32_t)n;
            }
            uint64_t a1 = rdtsc();
            Ext4::Close(fd);
            log_fixed3("[EXT4BENCH] fd write 1M: ", mbps_x1000(done, a1 - a0, hz), "MB/s");
            dev_report("fd write", hz);
            fd = Ext4::Open(p2, 1);
            if (fd >= 0) {
                mark();
                a0 = rdtsc();
                uint32_t rd = 0;
                while (rd < SEQ_BYTES) {
                    int n = Ext4::Read(fd, rbuf + rd, 128u * 1024u);
                    if (n <= 0) break;
                    rd += (uint32_t)n;
                }
                a1 = rdtsc();
                Ext4::Close(fd);
                bool v3 = rd == done && done == SEQ_BYTES;
                if (v3) for (uint32_t i = 0; i < SEQ_BYTES; i++) if (rbuf[i] != payload[i]) { v3 = false; break; }
                log_fixed3("[EXT4BENCH] fd read 128K: ", mbps_x1000(rd, a1 - a0, hz), "MB/s");
                dev_report("fd read", hz);
                SerialLogger::Log("[EXT4BENCH] fd verify="); SerialLogger::Log(v3 ? "OK\r\n" : "MISMATCH\r\n");
                verify = verify && v3;
            }
        } else {
            SerialLogger::Log("[EXT4BENCH] fd phase: open FAIL\r\n");
        }
    }
    KernelHeap::Free(rbuf);

    // small files: create + write + close, 512 x 512 bytes
    const int SMALL_N = 512, SMALL_BYTES = 512;
    uint8_t* small = (uint8_t*)KernelHeap::Alloc(SMALL_BYTES);
    char path[64];
    if (!small) {
        SerialLogger::Log("[EXT4BENCH] FAIL: alloc small\r\n");
        KernelHeap::Free(payload);
        return false;
    }
    for (int i = 0; i < SMALL_BYTES; i++) small[i] = (uint8_t)(i + 1);
    mark();
    uint64_t s0 = rdtsc();
    int made = 0;
    for (int i = 0; i < SMALL_N; i++) {
        name_n(path, "/e4bench/f", i);
        if (Ext4::WriteFile(path, small, SMALL_BYTES) != SMALL_BYTES) break;
        made++;
    }
    uint64_t s1 = rdtsc();
    KernelHeap::Free(small);
    SerialLogger::Log("[EXT4BENCH] small files: "); SerialLogger::LogDec(made);
    SerialLogger::Log(" created ("); SerialLogger::LogDec(SMALL_BYTES); SerialLogger::Log(" B each) in ");
    SerialLogger::LogDec((int)ms_x1000(s1 - s0, hz) / 1000); SerialLogger::Log(" ms, ");
    SerialLogger::LogDec((int)ops_per_s((uint64_t)made, s1 - s0, hz)); SerialLogger::Log(" files/s\r\n");
    dev_report("small create", hz);
    if (made != SMALL_N) {
        SerialLogger::Log("[EXT4BENCH] FAIL: only "); SerialLogger::LogDec(made);
        SerialLogger::Log(" of "); SerialLogger::LogDec(SMALL_N); SerialLogger::Log(" small files\r\n");
        KernelHeap::Free(payload);
        return false;
    }

    // small-file random read IOPS (path lookup + read each time)
    uint8_t rb[SMALL_BYTES];
    const int RAND_N = 2000;
    uint32_t rng = 0x12345678u;
    int bad = 0;
    mark();
    uint64_t q0 = rdtsc();
    for (int i = 0; i < RAND_N; i++) {
        rng = rng * 1103515245u + 12345u;
        int id = (int)((rng >> 8) % (uint32_t)SMALL_N);
        name_n(path, "/e4bench/f", id);
        int n = Ext4::ReadWholeFile(path, rb, SMALL_BYTES);
        if (n != SMALL_BYTES || rb[0] != 1 || rb[SMALL_BYTES - 1] != (uint8_t)SMALL_BYTES) bad++;
    }
    uint64_t q1 = rdtsc();
    SerialLogger::Log("[EXT4BENCH] small random read: ");
    SerialLogger::LogDec((int)ops_per_s(RAND_N, q1 - q0, hz)); SerialLogger::Log(" IOPS (");
    SerialLogger::LogDec(RAND_N); SerialLogger::Log(" x "); SerialLogger::LogDec(SMALL_BYTES);
    SerialLogger::Log(" B, bad="); SerialLogger::LogDec(bad); SerialLogger::Log(")\r\n");
    dev_report("small read", hz);

    // directory listing + stat of every entry, the way `ls -l` would
    struct Tmp { Ext4DirInfo* p; ~Tmp() { if (p) KernelHeap::Free(p); } }
        tmp{ (Ext4DirInfo*)KernelHeap::Alloc(sizeof(Ext4DirInfo) * 600) };
    Ext4DirInfo* ents = tmp.p;
    if (!ents) { SerialLogger::Log("[EXT4BENCH] FAIL: no memory\r\n"); return false; }
    mark();
    uint64_t l0 = rdtsc();
    int n = Ext4::ListDir(dir, ents, 600);
    uint64_t l1 = rdtsc();
    if (n > 0) {
        char full[96];
        uint64_t st0 = rdtsc();
        int seen = 0;
        for (int i = 0; i < n; i++) {
            int p = 0;
            for (int k = 0; dir[k] && p < 80; k++) full[p++] = dir[k];
            if (p < 80) full[p++] = '/';
            for (int k = 0; ents[i].name[k] && p < 90; k++) full[p++] = ents[i].name[k];
            full[p] = 0;
            Ext4Inode in;
            if (Ext4::Stat(full, &in) == 0) seen++;
        }
        uint64_t st1 = rdtsc();
        SerialLogger::Log("[EXT4BENCH] dir listing: "); SerialLogger::LogDec(n);
        SerialLogger::Log(" entries in "); SerialLogger::LogDec((int)us_of(l1 - l0, hz));
        SerialLogger::Log(" us, stat "); SerialLogger::LogDec(seen); SerialLogger::Log(" in ");
        SerialLogger::LogDec((int)us_of(st1 - st0, hz)); SerialLogger::Log(" us\r\n");
        dev_report("list+stat", hz);
    } else {
        SerialLogger::Log("[EXT4BENCH] FAIL: ListDir rc="); SerialLogger::LogDec(n); SerialLogger::Log("\r\n");
    }

    // 1000 x 4 KB appends to one file through an fd (a log writer)
    {
        const char* p3 = "/e4bench/app.log";
        int fd = Ext4::CreateFile(p3, 0644) == 0 ? Ext4::Open(p3, 3) : -1;
        if (fd >= 0) {
            mark();
            uint64_t a0 = rdtsc();
            int k = 0;
            for (; k < 1000; k++) if (Ext4::Write(fd, payload + (uint32_t)k * 4096u, 4096u) != 4096) break;
            uint64_t a1 = rdtsc();
            Ext4::Close(fd);
            SerialLogger::Log("[EXT4BENCH] append 4K: "); SerialLogger::LogDec(k);
            SerialLogger::Log(" in "); SerialLogger::LogDec((int)us_of(a1 - a0, hz) / 1000);
            SerialLogger::Log(" ms, "); SerialLogger::LogDec((int)ops_per_s((uint64_t)k, a1 - a0, hz));
            SerialLogger::Log(" ops/s\r\n");
            dev_report("append", hz);
        }
    }

    // cleanup (the benchmark must leave the volume as it found it), timed: unlink is metadata only
    mark();
    uint64_t u0 = rdtsc();
    Ext4::Unlink("/e4bench/seq.bin");
    Ext4::Unlink("/e4bench/fd.bin");
    Ext4::Unlink("/e4bench/app.log");
    for (int i = 0; i < SMALL_N; i++) {
        name_n(path, "/e4bench/f", i);
        Ext4::Unlink(path);
    }
    Ext4::Rmdir(dir);
    uint64_t u1 = rdtsc();
    SerialLogger::Log("[EXT4BENCH] unlink: 515 files + rmdir in "); SerialLogger::LogDec((int)us_of(u1 - u0, hz) / 1000);
    SerialLogger::Log(" ms, "); SerialLogger::LogDec((int)ops_per_s(515, u1 - u0, hz)); SerialLogger::Log(" files/s\r\n");
    dev_report("unlink", hz);

    KernelHeap::Free(payload);
    SerialLogger::Log(verify ? "[EXT4BENCH] verify all OK\r\n" : "[EXT4BENCH] verify FAILED\r\n");
    SerialLogger::Log("[EXT4BENCH] end\r\n");
    return verify;
}
