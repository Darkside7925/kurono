#include "fat32_bench.h"
#include "fat32.h"
#include "../drivers/serial.h"
#include "../drivers/cpu_detect.h"
#include "../kernel/heap.h"

//  fat32_bench - see fat32_bench.h. The workload is deliberately identical to
//  Ext4Bench (same sizes, same file count) so the two logs can be compared
//  directly. FAT32 has no unlink here, so nothing is removed at the end: run it
//  on a disposable image (tools/lwext4/test/qemu_fat32.sh copies the master).
//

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
    uint64_t ops_per_s(uint64_t ops, uint64_t cycles, uint64_t hz) {
        if (!cycles) cycles = 1;
        return (ops * hz) / cycles;
    }

    //  build "<dir>/<prefix><n>" without a strcat, same shape as Ext4Bench.
    int build_path(char* out, const char* dir, const char* base, int n) {
        int p = 0;
        for (int k = 0; dir[k] && p < 90; k++) out[p++] = dir[k];
        if (p < 90) out[p++] = '/';
        for (int k = 0; base[k] && p < 90; k++) out[p++] = base[k];
        char d[8]; int dl = 0;
        if (n == 0) d[dl++] = '0';
        while (n) { d[dl++] = (char)('0' + n % 10); n /= 10; }
        for (int k = dl - 1; k >= 0; k--) out[p++] = d[k];
        out[p] = 0;
        return p;
    }
}

bool Fat32Bench::Run() {
    if (!FAT32::IsMounted()) {
        SerialLogger::Log("[FAT32BENCH] FAIL: no FAT32 volume mounted\r\n");
        return false;
    }
    uint64_t hz = tsc_hz();
    SerialLogger::Log("[FAT32BENCH] begin (tsc hz=");
    SerialLogger::LogDec((int)(hz / 1000000ull)); SerialLogger::Log(" MHz)\r\n");

    // prove the write path before the whole workload: a plain file in the root
    // directory exercises cluster alloc + FAT write + a root dirent without
    // touching directory creation, so a failure here names the primitive.
    {
        uint8_t probe[8] = {1,2,3,4,5,6,7,8};
        int pw = FAT32::WriteFile("/fprobe.bin", probe, sizeof(probe));
        SerialLogger::Log("[FAT32BENCH] probe write rc="); SerialLogger::LogDec(pw);
        SerialLogger::Log(" size="); SerialLogger::LogDec(FAT32::GetFileSize("/fprobe.bin"));
        SerialLogger::Log("\r\n");
    }

    const char* dir = "/fatbench";
    int mk = FAT32::Mkdirs(dir);
    SerialLogger::Log("[FAT32BENCH] mkdir rc="); SerialLogger::LogDec(mk);
    SerialLogger::Log("\r\n");
    if (mk != 0) {
        SerialLogger::Log("[FAT32BENCH] FAIL: mkdir "); SerialLogger::Log(dir); SerialLogger::Log("\r\n");
        return false;
    }

    // sequential write: one large file, same 32 MB as ext4
    const uint32_t SEQ_BYTES = 32u * 1024u * 1024u;
    uint8_t* payload = (uint8_t*)KernelHeap::Alloc(SEQ_BYTES);
    if (!payload) {
        SerialLogger::Log("[FAT32BENCH] FAIL: alloc payload\r\n");
        return false;
    }
    for (uint32_t i = 0; i < SEQ_BYTES; i++) payload[i] = (uint8_t)(i * 2654435761u >> 24);

    uint64_t w0 = rdtsc();
    int wr = FAT32::WriteFile("/fatbench/seq.bin", payload, SEQ_BYTES);
    uint64_t w1 = rdtsc();
    if (wr != 0) {   // FAT32::WriteFile returns 0 on success
        SerialLogger::Log("[FAT32BENCH] FAIL: seq write rc="); SerialLogger::LogDec(wr); SerialLogger::Log("\r\n");
        KernelHeap::Free(payload);
        return false;
    }
    log_fixed3("[FAT32BENCH] seq write: ", mbps_x1000(SEQ_BYTES, w1 - w0, hz), "MB/s");

    uint8_t* rbuf = (uint8_t*)KernelHeap::Alloc(SEQ_BYTES);
    if (!rbuf) {
        SerialLogger::Log("[FAT32BENCH] FAIL: alloc rbuf\r\n");
        KernelHeap::Free(payload);
        return false;
    }
    uint64_t r0 = rdtsc();
    int got = FAT32::ReadFile("/fatbench/seq.bin", rbuf, SEQ_BYTES);
    uint64_t r1 = rdtsc();
    bool verify = (got == (int)SEQ_BYTES);
    if (verify) for (uint32_t i = 0; i < SEQ_BYTES; i++) if (rbuf[i] != payload[i]) { verify = false; break; }
    log_fixed3("[FAT32BENCH] seq read: ", mbps_x1000(SEQ_BYTES, r1 - r0, hz), "MB/s");
    SerialLogger::Log("[FAT32BENCH] seq read verify="); SerialLogger::Log(verify ? "OK" : "MISMATCH");
    SerialLogger::Log("\r\n");
    KernelHeap::Free(rbuf);

    // small files: create + write, 512 x 512 bytes
    const int SMALL_N = 512, SMALL_BYTES = 512;
    uint8_t* small = (uint8_t*)KernelHeap::Alloc(SMALL_BYTES);
    char path[128];
    if (!small) {
        SerialLogger::Log("[FAT32BENCH] FAIL: alloc small\r\n");
        KernelHeap::Free(payload);
        return false;
    }
    for (int i = 0; i < SMALL_BYTES; i++) small[i] = (uint8_t)(i + 1);
    uint64_t s0 = rdtsc();
    int made = 0;
    for (int i = 0; i < SMALL_N; i++) {
        build_path(path, dir, "f", i);
        if (FAT32::WriteFile(path, small, SMALL_BYTES) == 0) made++;
    }
    uint64_t s1 = rdtsc();
    KernelHeap::Free(small);
    SerialLogger::Log("[FAT32BENCH] small files: "); SerialLogger::LogDec(made);
    SerialLogger::Log(" created ("); SerialLogger::LogDec(SMALL_BYTES); SerialLogger::Log(" B each) in ");
    SerialLogger::LogDec((int)ms_x1000(s1 - s0, hz) / 1000); SerialLogger::Log(" ms, ");
    SerialLogger::LogDec((int)ops_per_s((uint64_t)made, s1 - s0, hz)); SerialLogger::Log(" files/s\r\n");
    if (made != SMALL_N) {
        SerialLogger::Log("[FAT32BENCH] FAIL: only "); SerialLogger::LogDec(made);
        SerialLogger::Log(" of "); SerialLogger::LogDec(SMALL_N); SerialLogger::Log(" small files\r\n");
        KernelHeap::Free(payload);
        return false;
    }

    // small-file random read IOPS
    uint8_t rb[SMALL_BYTES];
    const int RAND_N = 2000;
    uint32_t rng = 0x12345678u;
    int bad = 0;
    uint64_t q0 = rdtsc();
    for (int i = 0; i < RAND_N; i++) {
        rng = rng * 1103515245u + 12345u;
        int id = (int)((rng >> 8) % (uint32_t)SMALL_N);
        build_path(path, dir, "f", id);
        int n = FAT32::ReadFile(path, rb, SMALL_BYTES);
        if (n != SMALL_BYTES || rb[0] != 1 || rb[SMALL_BYTES - 1] != (uint8_t)SMALL_BYTES) bad++;
    }
    uint64_t q1 = rdtsc();
    SerialLogger::Log("[FAT32BENCH] small random read: ");
    SerialLogger::LogDec((int)ops_per_s(RAND_N, q1 - q0, hz)); SerialLogger::Log(" IOPS (");
    SerialLogger::LogDec(RAND_N); SerialLogger::Log(" x "); SerialLogger::LogDec(SMALL_BYTES);
    SerialLogger::Log(" B, bad="); SerialLogger::LogDec(bad); SerialLogger::Log(")\r\n");

    static char listing[4096];
    uint64_t l0 = rdtsc();
    int ln = FAT32::ListDir(dir, listing, sizeof(listing));
    uint64_t l1 = rdtsc();
    if (ln > 0) {
        int lines = 0;
        for (int i = 0; i < ln; i++) if (listing[i] == '\n') lines++;
        SerialLogger::Log("[FAT32BENCH] dir listing: "); SerialLogger::LogDec(lines);
        SerialLogger::Log(" entries in "); SerialLogger::LogDec((int)ms_x1000(l1 - l0, hz) / 1000);
        SerialLogger::Log(" ms\r\n");
    } else {
        SerialLogger::Log("[FAT32BENCH] FAIL: ListDir rc="); SerialLogger::LogDec(ln); SerialLogger::Log("\r\n");
    }

    // no unlink in this FAT32 driver: the disposable image keeps them.
    KernelHeap::Free(payload);
    SerialLogger::Log("[FAT32BENCH] end\r\n");
    return true;
}
