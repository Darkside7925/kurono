// bootcfg: see bootcfg.h.
#include "bootcfg.h"
#include "../drivers/disklog.h"
#include "../drivers/serial.h"
#include "../kernel/pmm.h"
#include "../proc/scheduler.h"
#include "../hal/hal.h"
#include "../kernel/kcrash.h"   // the crash store opens in the watch process
#include "recovery_copy.h"      // the protected recovery kernel copy

namespace {

const char BOOT83[11] = { 'K','B','O','O','T',' ',' ',' ','C','F','G' };
const uint32_t MAGIC = 0x544F424Bu;   // 'KBOT'
volatile uint32_t g_lock = 0;

uint32_t fnv(const uint8_t* p, uint32_t n) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; }
    return h;
}
uint32_t rd32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
void wr32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
void rds(const uint8_t* p, char* out) { for (int i = 0; i < 31; i++) out[i] = (char)p[i]; out[31] = 0; }
void wrs(uint8_t* p, const char* s) { int i = 0; for (; i < 31 && s[i]; i++) p[i] = (uint8_t)s[i]; for (; i < 32; i++) p[i] = 0; }

// one 4 KiB bounce page: disklog reads into identity mapped ram.
alignas(4096) uint8_t g_page[4096];

bool load(uint64_t* lba, uint64_t* span) {
    uint32_t size = 0;
    if (DiskLog::RootFileExtent(BOOT83, lba, span, &size) != 0 || size != 512) return false;
    for (int i = 0; i < 512; i++) g_page[i] = 0;
    // the read lands in identity mapped ram (a pmm page), not in this static,
    // which sits in the high-half image.
    static uint8_t* rd = nullptr;
    if (!rd) rd = (uint8_t*)PMM::AllocBytes(4096);
    if (!rd) return false;
    if (DiskLog::ReadRootFile(BOOT83, rd, 4096, nullptr) != 0) return false;
    for (int i = 0; i < 512; i++) g_page[i] = rd[i];
    return rd32(g_page) == MAGIC && rd32(g_page + 508) == fnv(g_page, 508);
}

void decode(BootCfg::State* s) {
    s->boot_count = rd32(g_page + 8);
    s->flags = rd32(g_page + 12);
    rds(g_page + 16, s->last_good);
    s->trial_tries = rd32(g_page + 48);
    rds(g_page + 52, s->trial);
    rds(g_page + 84, s->current);
    s->confirmed_boot = rd32(g_page + 116);
    s->fail_streak = rd32(g_page + 120);
    s->recovery_reason = rd32(g_page + 124);
    rds(g_page + 128, s->previous);
    s->panic_boot = rd32(g_page + 160);
    s->panic_stop = rd32(g_page + 164);
    s->panic_uptime_s = rd32(g_page + 168);
    s->panic_streak = rd32(g_page + 172);
    s->panic_total = rd32(g_page + 176);
    s->recovery_fails = rd32(g_page + 180);
    for (int i = 0; i < 255; i++) s->oneshot[i] = (char)g_page[192 + i];
    s->oneshot[255] = 0;
}

void encode(const BootCfg::State& s) {
    wr32(g_page + 12, s.flags);
    wrs(g_page + 16, s.last_good);
    wr32(g_page + 48, s.trial_tries);
    wrs(g_page + 52, s.trial);
    wrs(g_page + 84, s.current);
    wr32(g_page + 116, s.confirmed_boot);
    wr32(g_page + 120, s.fail_streak);
    wr32(g_page + 124, s.recovery_reason);
    wrs(g_page + 128, s.previous);
    wr32(g_page + 160, s.panic_boot);
    wr32(g_page + 164, s.panic_stop);
    wr32(g_page + 168, s.panic_uptime_s);
    wr32(g_page + 172, s.panic_streak);
    wr32(g_page + 176, s.panic_total);
    wr32(g_page + 180, s.recovery_fails);
    {
        int i = 0;
        for (; i < 255 && s.oneshot[i]; i++) g_page[192 + i] = (uint8_t)s.oneshot[i];
        for (; i < 256; i++) g_page[192 + i] = 0;
    }
    wr32(g_page + 508, fnv(g_page, 508));
}

void lock() { while (__atomic_exchange_n(&g_lock, 1u, __ATOMIC_ACQUIRE)) __asm__ __volatile__("pause"); }
void unlock() { __atomic_store_n(&g_lock, 0u, __ATOMIC_RELEASE); }

void scopy(char* d, const char* s) { int i = 0; for (; i < 31 && s && s[i]; i++) d[i] = s[i]; d[i] = 0; }
bool seq(const char* a, const char* b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }

// the panic path's copy of KBOOT.CFG (PanicPrepare): its extent and its 512
// bytes as last read or written, kept in step by every Update.
alignas(4096) uint8_t g_pp_page[4096];
uint64_t g_pp_lba = 0;
uint32_t g_pp_gen = 0;
volatile bool g_pp_ok = false;
volatile bool g_recovery_boot = false;
volatile uint32_t g_window_min = 10;   // kurono.panic.window
void pp_keep(uint64_t lba, uint32_t gen) {
    for (int i = 0; i < 512; i++) g_pp_page[i] = g_page[i];
    g_pp_lba = lba; g_pp_gen = gen;
    __atomic_store_n(&g_pp_ok, true, __ATOMIC_RELEASE);
}

}  // namespace

namespace BootCfg {

bool Read(State* out) {
    lock();
    uint64_t lba, span;
    bool ok = load(&lba, &span);
    if (ok) decode(out);
    unlock();
    return ok;
}

bool Update(void (*edit)(State& s, void* ctx), void* ctx) {
    lock();
    uint64_t lba = 0, span = 0;
    const uint32_t gen = DiskLog::VolumeGen();
    bool ok = load(&lba, &span);
    if (ok) {
        State s;
        decode(&s);
        edit(s, ctx);
        encode(s);
        uint32_t lb = DiskLog::LbaSize();
        uint32_t n = lb ? (512 + lb - 1) / lb * lb : 512;
        ok = false;
        // a busy disk gives the write back: a few short tries.
        for (int t = 0; t < 50 && !ok; t++) {
            ok = DiskLog::WriteRootExtent(lba, g_page, n, gen);
            if (!ok) for (volatile int d = 0; d < 200000; d++) __asm__ __volatile__("pause");
        }
        if (ok && g_pp_ok) pp_keep(lba, gen);   // the panic copy follows the file
    }
    unlock();
    if (!ok) SerialLogger::Log("[bootcfg] KBOOT.CFG not updated (no file on the KURONO partition, or busy)\r\n");
    return ok;
}

bool RequestRecoveryOnce() {
    return Update([](State& s, void*) { s.flags |= F_RECOVERY_ONCE; s.recovery_reason = 1; }, nullptr);
}
bool RequestSafeStartOnce() {
    return Update([](State& s, void*) { s.flags |= F_SAFE_ONCE; }, nullptr);
}
bool RequestPreviousOnce() {
    return Update([](State& s, void*) { s.flags |= F_PREVIOUS_ONCE; }, nullptr);
}

void ConfirmDesktop(const char* slot) {
    bool ok = Update([](State& s, void* c) {
        const char* sl = (const char*)c;
        s.fail_streak = 0;
        s.confirmed_boot = s.boot_count;
        s.recovery_reason = 0;
        s.flags &= ~(uint32_t)F_TRIAL_FAILED;
        if (sl && sl[0] && s.trial[0] && seq(sl, s.trial)) {
            // the trial reached the desktop: it becomes the default.
            scopy(s.previous, s.current[0] ? s.current : "EMBEDDED");
            scopy(s.current, s.trial);
            s.trial[0] = 0;
            s.trial_tries = 0;
        }
        scopy(s.last_good, sl && sl[0] ? sl : "EMBEDDED");
    }, (void*)slot);
    if (ok) SerialLogger::Log("[bootcfg] desktop confirmed\r\n");
}

void CleanRestart();   // needs g_slot and g_desktop below

bool SetTrial(const char* name83, uint32_t tries) {
    struct A { const char* n; uint32_t t; } a = { name83, tries };
    return Update([](State& s, void* c) {
        A* x = (A*)c;
        scopy(s.trial, x->n);
        s.trial_tries = x->t;
        s.flags &= ~(uint32_t)F_TRIAL_FAILED;
    }, &a);
}

namespace {
char g_slot[32];
volatile bool g_desktop = false;

// a kernel process entry must never return (there is no exit path behind
// it): park here once the job is done.
[[noreturn]] void park() { for (;;) Scheduler::SleepMs(600000); }

volatile bool g_kcrash_disk = false;   // kurono.kcrash=1
volatile bool g_may_create = false;    // started by our efi loader from an installed system

// a KURONO partition without KBOOT.CFG has no boot watch and no Recovery after failed starts:
// write a fresh one, the same bytes the installer writes. only when the file is really missing
// (2): a partition that cannot be read is left alone, and an existing file is never replaced.
void create_if_missing() {
    uint64_t size = 0;
    if (!g_may_create || DiskLog::StatRootFile(BOOT83, &size) != 2) return;
    lock();
    for (int i = 0; i < 512; i++) g_page[i] = 0;
    KCrash::BootFileImage(g_page);
    const int rc = DiskLog::WriteRootFile(BOOT83, g_page, 512);
    unlock();
    SerialLogger::Log(rc == 0 ? "[bootwatch] KBOOT.CFG was missing, created\r\n" : "[bootwatch] KBOOT.CFG is missing and could not be created: ");
    if (rc != 0) { SerialLogger::Log(DiskLog::RootFileMsg(rc)); SerialLogger::Log("\r\n"); }
}

[[noreturn]] void watch_entry() {
    KCrash::BootInit(g_kcrash_disk);   // creates KBOOT.CFG with kurono.kcrash=1 (fix 4)
    create_if_missing();
    State s;
    if (!Read(&s)) {
        SerialLogger::Log("[bootwatch] no KBOOT.CFG: nothing to confirm\r\n");
        park();
    }
    PanicPrepare();
    bool trial = g_slot[0] && s.trial[0] && seq(g_slot, s.trial);
    SerialLogger::Log("[bootwatch] slot=");
    SerialLogger::Log(g_slot[0] ? g_slot : "(none)");
    SerialLogger::Log(trial ? " (trial)\r\n" : "\r\n");
    uint32_t waited = 0;
    while (!g_desktop) {
        Scheduler::SleepMs(1000);
        if (++waited >= kTrialDeadlineS && trial) {
            // the new kernel never reached the desktop: back to the previous one.
            SerialLogger::Log("[bootwatch] trial kernel has no desktop after the deadline, restarting\r\n");
            DiskLog::Flush();
            HAL::Reboot();
        }
    }
    for (uint32_t t = 0; t < kConfirmAfterS; t++) Scheduler::SleepMs(1000);
    ConfirmDesktop(g_slot);
    // a confirmed boot's kernel is a known-good one: keep a protected copy for
    // Recovery when there is none yet (recovery_copy.h).
    RecoveryCopy::RefreshIfMissing();
    // a boot that ran through the panic window ends the panic streak: the
    // next panic starts from one again.
    while (Scheduler::NowMs() < (uint64_t)g_window_min * 60000ull) Scheduler::SleepMs(1000);
    {
        State now;
        if (Read(&now) && ((now.flags & F_PANIC_LAST) || now.panic_streak)) {
            if (Update([](State& st, void*) { st.flags &= ~(uint32_t)F_PANIC_LAST; st.panic_streak = 0; }, nullptr))
                SerialLogger::Log("[bootwatch] ran through the panic window: panic streak cleared\r\n");
        }
    }
    park();
}
}  // namespace

void StartWatch(const char* slot) {
    scopy(g_slot, slot ? slot : "");
    Scheduler::SpawnKernelProcess("bootwatch", watch_entry, PRIO_NORMAL, 16, 64);
}

void NoteDesktop() { g_desktop = true; }

void CleanRestart() {
    Update([](State& s, void*) {
        s.fail_streak = 0;
        if (g_desktop && g_slot[0] && s.trial[0] && seq(g_slot, s.trial)) s.trial_tries = 1;
    }, nullptr);
}

void SetPanicWindowMin(uint32_t minutes) { g_window_min = minutes ? minutes : 1; }
uint32_t PanicWindowMin() { return g_window_min; }

void PanicPrepare() {
    lock();
    uint64_t lba = 0, span = 0;
    const uint32_t gen = DiskLog::VolumeGen();
    if (load(&lba, &span)) pp_keep(lba, gen);
    unlock();
    SerialLogger::Log(g_pp_ok ? "[bootcfg] panic path ready (KBOOT.CFG extent kept)\r\n"
                              : "[bootcfg] no KBOOT.CFG: a panic cannot ask for Recovery\r\n");
}

// panic path: interrupts off, the other cpus parked by nmi. no lock (its
// holder may be a parked cpu), no allocation: the kept copy, one in-place
// write of its extent through disklog's bounded panic io.
int PanicNote(uint32_t stop_code, uint64_t uptime_ms) {
    if (!__atomic_load_n(&g_pp_ok, __ATOMIC_ACQUIRE)) return 0;
    uint8_t* b = g_pp_page;
    if (rd32(b) != MAGIC || rd32(b + 508) != fnv(b, 508)) return 0;
    uint32_t flags = rd32(b + 12);
    bool early = !g_desktop || uptime_ms < (uint64_t)g_window_min * 60000ull;
    bool prev = (flags & F_PANIC_LAST) != 0;
    uint32_t streak = rd32(b + 172);
    int ret = 1;
    if (g_recovery_boot) {
        // Recovery itself died: never loop back into it from here; the loader
        // (or KernelDecide) sees F_IN_RECOVERY still set and falls back.
        wr32(b + 180, rd32(b + 180) + 1);
    } else {
        streak = (prev && early) ? streak + 1 : 1;
        if (streak >= 2) {
            flags |= F_RECOVERY_ONCE;
            wr32(b + 124, R_REPEAT_PANIC);
            ret = 2;
        }
        // this boot failed: a next boot that dies before its desktop makes it
        // two in a row, which is the loader's Recovery rule.
        if (rd32(b + 120) < 1) wr32(b + 120, 1);
    }
    flags |= F_PANIC_LAST;
    wr32(b + 12, flags);
    wr32(b + 160, rd32(b + 8));
    wr32(b + 164, stop_code);
    wr32(b + 168, (uint32_t)(uptime_ms / 1000));
    wr32(b + 172, streak);
    wr32(b + 176, rd32(b + 176) + 1);
    wr32(b + 508, fnv(b, 508));
    uint32_t lb = DiskLog::LbaSize();
    uint32_t n = lb ? (512 + lb - 1) / lb * lb : 512;
    if (n > sizeof(g_pp_page)) return 0;
    for (int t = 0; t < 3; t++)
        if (DiskLog::WriteRootExtent(g_pp_lba, b, n, g_pp_gen)) return ret;
    return 0;
}

void SetRecoveryBoot(bool on) {
    g_recovery_boot = on;
    if (on && !g_pp_ok) PanicPrepare();
}

int KernelDecide(bool* safe) {
    if (safe) *safe = false;
    struct D { int reason; bool safe; bool oneshot; } d = { 0, false, false };
    bool ok = Update([](State& s, void* c) {
        D* x = (D*)c;
        int r = 0;
        if (s.flags & F_IN_RECOVERY) {
            // the last recovery boot never reached its home screen.
            s.recovery_fails++;
            r = R_RECOVERY_FAILED;
        } else if (s.flags & F_RECOVERY_ONCE) {
            r = s.recovery_reason ? (int)s.recovery_reason : (int)R_ASKED;
        } else if (s.fail_streak >= 2) {
            r = R_FAILED_BOOTS;
        }
        if (r) {
            s.flags &= ~(uint32_t)F_RECOVERY_ONCE;
            s.flags |= F_IN_RECOVERY;
            s.fail_streak = 0;
            s.recovery_reason = (uint32_t)r;
        } else {
            if (s.flags & F_SAFE_ONCE) { s.flags &= ~(uint32_t)F_SAFE_ONCE; x->safe = true; }
            s.fail_streak++;   // ConfirmDesktop clears it again
        }
        x->oneshot = (s.flags & F_ONESHOT) != 0;
        x->reason = r;
    }, &d);
    if (!ok) return 0;
    if (safe) *safe = d.safe;
    SerialLogger::Log("[bootcfg] no EFI loader: kernel boot decision, recovery reason=");
    SerialLogger::LogDec(d.reason);
    SerialLogger::Log(d.safe ? " safe=1\r\n" : "\r\n");
    if (d.oneshot) SerialLogger::Log("[bootcfg] one-time flags wait for an EFI loader boot\r\n");
    return d.reason;
}

void RecoveryReached() {
    State s;
    if (!Read(&s)) return;
    if (!(s.flags & F_IN_RECOVERY) && !s.recovery_fails) return;
    if (Update([](State& st, void*) { st.flags &= ~(uint32_t)F_IN_RECOVERY; st.recovery_fails = 0; }, nullptr))
        SerialLogger::Log("[bootcfg] recovery home reached\r\n");
}

bool SetOneShotFlags(const char* flags) {
    return Update([](State& s, void* c) {
        const char* f = (const char*)c;
        int i = 0;
        for (; f && f[i] && i < 255; i++) s.oneshot[i] = f[i];
        s.oneshot[i] = 0;
        if (i) s.flags |= F_ONESHOT; else s.flags &= ~(uint32_t)F_ONESHOT;
    }, (void*)flags);
}
void SetCrashStoreDisk(bool on) { g_kcrash_disk = on; }
void SetMayCreate(bool on) { g_may_create = on; }

}  // namespace BootCfg

// end of file.
