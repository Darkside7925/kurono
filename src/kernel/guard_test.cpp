//  guard_test - ways to hurt the kernel on purpose, for the tests in tools/ktest. only the shell commands
//  `crash KIND` and `kguard NAME` lead here, both for an administrator.
#include "guard_test.h"
#include "types.h"
#include "heap.h"
#include "hrtimer.h"
#include "kld_bt.h"
#include "../drivers/disklog.h"
#include "../fs/kvfs.h"
#include "../fs/vfs_walk.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../proc/scheduler.h"
#include "../proc/smp.h"

namespace GuardTest {
namespace {

bool is(const char* a, const char* b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }

volatile uint32_t g_caller = 0;       // cpu that asked
volatile uint32_t g_ready = 0;        // the helper is where it should be
volatile uint64_t g_at = 0;           // tsc at which both cpus fail
inline uint64_t tsc() { uint32_t lo, hi; __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi)); return ((uint64_t)hi << 32) | lo; }

// rbp holds an address nothing is mapped at: the kernel is built without frame pointers, so any value can
// be in it when a fault comes
[[noreturn]] __attribute__((noinline)) void die_rbp() {
    __asm__ __volatile__("movabsq $0x0000700000001000, %%rbp; ud2" ::: "memory");
    __builtin_unreachable();
}
void irq_cb(uint32_t, void*) { die_rbp(); }

[[noreturn]] void holder_entry() {
    if (SMP::CpuIndex() == g_caller) { g_ready = 2; for (;;) Scheduler::SleepMs(60000); }
    KernelHeap::HoldForTest(&g_ready);
}
[[noreturn]] void second_entry() {
    if (SMP::CpuIndex() == g_caller) { g_ready = 2; for (;;) Scheduler::SleepMs(60000); }
    __asm__ __volatile__("cli");
    g_ready = 1;
    while (!g_at) __asm__ __volatile__("pause");
    while (tsc() < g_at) {}
    __asm__ __volatile__("movabsq $0xBBBBBBBBBBBBBBBB, %%r12; ud2" ::: "memory");
    for (;;) {}
}
bool helper(const char* name, void (*fn)()) {
    g_caller = SMP::CpuIndex(); g_ready = 0; g_at = 0;
    if (!Scheduler::SpawnKernelProcess(name, (KernelProcessEntry)fn, PRIO_HIGH, 32, 64)) return false;
    const uint64_t t0 = Timer::GetRealMs64();
    while (!g_ready && Timer::GetRealMs64() - t0 < 3000) __asm__ __volatile__("pause");
    return g_ready == 1;
}

// a reader of a root file goes on while the volume is closed and opened again, as when the setup formats the
// partition this session runs from
volatile bool g_stop = false;
volatile uint32_t g_reads = 0, g_gone = 0;
[[noreturn]] void reader_entry() {
    static uint8_t b[65536];
    while (!g_stop) {
        if (DiskLog::ReadRootFileAt("GIT     ELF", 300000, b, sizeof(b)) > 0) g_reads++; else g_gone++;
        if (DiskLog::ReadRootFileStream("BASH    ELF", 200000, b, sizeof(b)) > 0) g_reads++; else g_gone++;
        Scheduler::YieldNow();
    }
    g_ready = 1;
    for (;;) Scheduler::SleepMs(60000);
}
}  // namespace

const char* Panic(const char* how) {
    if (is(how, "rbp")) die_rbp();
    if (is(how, "rsp")) {
        __asm__ __volatile__("cli; movabsq $0x0000700000002000, %%rsp; ud2" ::: "memory");
        __builtin_unreachable();
    }
    if (is(how, "irq")) { HRTimer::Add("panictest", 20, irq_cb, nullptr); Scheduler::SleepMs(3000); return "the timer did not come\n"; }
    if (is(how, "lock")) {
        if (!helper("lockholder", holder_entry)) return "the helper runs on this cpu, nothing done\n";
        die_rbp();
    }
    if (is(how, "two")) {
        if (!helper("secondpanic", second_entry)) return "the helper runs on this cpu, nothing done\n";
        const uint64_t at = tsc() + Timer::TscPerMs() * 20;
        g_at = at;
        __asm__ __volatile__("cli");
        while (tsc() < at) {}
        __asm__ __volatile__("movabsq $0xAAAAAAAAAAAAAAAA, %%r12; ud2" ::: "memory");
        __builtin_unreachable();
    }
    return nullptr;
}

const char* Run(const char* what) {
    if (is(what, "diskclose")) {
        g_stop = false; g_ready = 0; g_reads = g_gone = 0;
        if (!Scheduler::SpawnKernelProcess("rootreader", (KernelProcessEntry)reader_entry, PRIO_NORMAL, 64, 128)) return "no reader\n";
        for (int i = 0; i < 12; i++) {
            Scheduler::SleepMs(60);
            DiskLog::Close();
            Scheduler::SleepMs(30);
            DiskLog::Reopen();
            DiskLog::FindKuronoWindow();
            DiskLog::Init();
        }
        Scheduler::SleepMs(500);
        const uint32_t before = g_reads;
        Scheduler::SleepMs(500);
        g_stop = true;
        for (int i = 0; i < 100 && !g_ready; i++) Scheduler::SleepMs(20);
        SerialLogger::Log("[kguard] diskclose reads="); SerialLogger::LogDec((int)g_reads);
        SerialLogger::Log(" refused="); SerialLogger::LogDec((int)g_gone); SerialLogger::Log("\r\n");
        return g_reads > before ? "diskclose PASS\n" : "diskclose FAILED: nothing can be read after the volume was opened again\n";
    }
    if (is(what, "btlist")) {
        // a paired mouse, then 40 unknown devices, one after another.
        static KldBt::BtStatus st;
        char line[] = "found AA:BB:CC:00:00:00 2 -60 x";
        auto put = [&](int k) { line[18] = "0123456789ABCDEF"[(k >> 4) & 15]; line[19] = "0123456789ABCDEF"[k & 15]; };
        KldBt::FeedForTest("known AA:BB:CC:FF:FF:FF 1 test mouse");
        for (int i = 0; i < 40; i++) { put(i); KldBt::FeedForTest(line); }
        KldBt::GetStatus(&st);
        bool mouse = false, last = false;
        for (int i = 0; i < st.dev_count; i++) {
            if (is(st.devs[i].addr, "AA:BB:CC:FF:FF:FF")) mouse = st.devs[i].paired;
            if (is(st.devs[i].addr, "AA:BB:CC:00:27:00")) last = true;
        }
        for (int i = 0; i < 40; i++) { char f[] = "forgotten AA:BB:CC:00:00:00"; f[22] = "0123456789ABCDEF"[(i >> 4) & 15]; f[23] = "0123456789ABCDEF"[i & 15]; KldBt::FeedForTest(f); }
        KldBt::FeedForTest("forgotten AA:BB:CC:FF:FF:FF");
        return !mouse ? "btlist FAILED: the paired device is gone\n" : !last ? "btlist FAILED: the 40th device is not in the list\n" : "btlist PASS\n";
    }
    // a file whose bytes are in the kernel image, written to in the middle: the rest of it stays
    if (is(what, "borrowed")) {
        static uint8_t blob[200000], got[64];
        for (uint32_t i = 0; i < sizeof(blob); i++) blob[i] = (uint8_t)(i * 7 + (i >> 8));
        KVFS::WriteFileStatic("/tmp/kguard.b", blob, sizeof(blob));
        const int fd = KVFS::Open("/tmp/kguard.b", 3);
        KVFS::Seek(fd, 1000, 0);
        const int w = KVFS::Write(fd, "0123456789", 10);
        const int pw = KVFS::PWrite(fd, "abcdefghij", 10, 30);
        KVFS::Close(fd);
        bool ok = w == 10 && pw == 10 && KVFS::GetFileSize("/tmp/kguard.b") == (int)sizeof(blob);
        for (uint32_t at = 0; at < sizeof(blob) && ok; at += 64) {
            const uint32_t n = sizeof(blob) - at < 64 ? (uint32_t)sizeof(blob) - at : 64;
            ok = KVFS::ReadFileAt("/tmp/kguard.b", at, got, n) == (int)n;
            for (uint32_t i = 0; i < n && ok; i++) {
                const uint32_t p = at + i;
                const uint8_t want = p >= 1000 && p < 1010 ? (uint8_t)('0' + p - 1000) : p >= 30 && p < 40 ? (uint8_t)('a' + p - 30) : blob[p];
                ok = got[i] == want;
            }
        }
        KVFS::Unlink("/tmp/kguard.b");
        return ok ? "borrowed PASS\n" : "borrowed FAILED: the file is not what was written\n";
    }
    // a whole tree goes: links in it and to it leave what they point at alone, a file that is still open does
    // not become somebody else's, and the memory comes back
    if (is(what, "rmtree")) {
        KVFS::Mkdirs("/tmp/kguard.keep"); KVFS::WriteFile("/tmp/kguard.keep/f", "stay", 4);
        KVFS::Symlink("/tmp/kguard.l", "/tmp/kguard.keep");
        VfsWalk::RmTree("/tmp/kguard.l");
        const bool kept = KVFS::Exists("/tmp/kguard.keep/f"), gone = !KVFS::Exists("/tmp/kguard.l");
        KVFS::Mkdirs("/tmp/kguard.t"); KVFS::WriteFile("/tmp/kguard.t/open", "old", 3);
        const int a = KVFS::Open("/tmp/kguard.t/open", 3);
        VfsWalk::RmTree("/tmp/kguard.t");
        const int b = KVFS::Open("/tmp/kguard.keep/f", 3);
        const bool own = a != b;
        if (own) KVFS::Close(a);
        KVFS::Close(b);
        static uint8_t page[4096];
        char p[] = "/tmp/kguard.m/d0/f000";
        const size_t before = KernelHeap::GetUsed();
        for (int d = 0; d < 4; d++) {
            p[15] = (char)('0' + d); p[16] = 0; KVFS::Mkdirs(p); p[16] = '/';
            for (int i = 0; i < 400; i++) { p[18] = (char)('0' + i / 100); p[19] = (char)('0' + i / 10 % 10); p[20] = (char)('0' + i % 10); KVFS::WriteFile(p, page, sizeof(page)); }
        }
        const size_t full = KernelHeap::GetUsed();
        VfsWalk::RmTree("/tmp/kguard.m");
        size_t after = KernelHeap::GetUsed();
        // a program that starts meanwhile holds its image in the heap for a moment (busybox, 2 mb): look again
        for (int w = 0; w < 20 && after > before + (full - before) / 10; w++) { Scheduler::SleepMs(100); after = KernelHeap::GetUsed(); }
        SerialLogger::Log("[kguard] rmtree heap kb before="); SerialLogger::LogDec((int)(before >> 10));
        SerialLogger::Log(" full="); SerialLogger::LogDec((int)(full >> 10)); SerialLogger::Log(" after="); SerialLogger::LogDec((int)(after >> 10)); SerialLogger::Log("\r\n");
        KVFS::Unlink("/tmp/kguard.l"); VfsWalk::RmTree("/tmp/kguard.keep");
        return !kept || !gone ? "rmtree FAILED: deleting a link deleted what it points at\n" : !own ? "rmtree FAILED: an open file became another one\n"
             : after > before + (full - before) / 10 ? "rmtree FAILED: the memory did not come back\n" : "rmtree PASS\n";
    }
    return nullptr;
}

}  // namespace GuardTest

// end of file.
