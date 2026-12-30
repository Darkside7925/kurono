//  kurono os - the workshop's test guest (see workguest.h)
#include "../hotswap/hotswap.h"
#include "workguest.h"
#include "work_chan.h"
#include "workdisk.h"
#include "vnvme.h"
#include "vm_host.h"
#include "mb2_boot.h"
#include "guest_mem.h"
#include "pci_passthrough.h"
#include "../fs/kvfs.h"
#include "../kernel/heap.h"
#include "../kernel/pmm.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../proc/scheduler.h"
#include "../linux/linux_syscall.h"
#include "../shell/shell.h"
#include "../security/admin.h"
#include "../fs/pathbuf.h"

extern uint32_t g_hv_reason_hist[80];   // hypervisor.cpp

namespace {
    volatile int g_want = 0;             // the next / running kurono guest is ours
    volatile int g_live = 0;             // guest memory may be touched
    volatile int g_hold = 0;
    volatile uint32_t g_req_busy = 0;
    uint64_t g_chan = 0;
    uint32_t g_seq = 0;
    volatile uint32_t g_owner_keep = 0;            // the session, also after its guest is gone
    volatile uint32_t g_owner = 0, g_job = 0;      // linux pids: whose guest it is, the kwork at work
    volatile int g_latch = 0;
    volatile int g_keep = 0;
    volatile uint32_t g_gen = 0;
    uint64_t g_tick_ms = 0, g_beat_ms = 0;
    uint32_t g_beat = 0, g_up = 0;
    char g_end[96];                      // why the last guest ended
    WorkGuest::Work g_work = {};
    volatile uint32_t g_work_lock = 0;
    uint64_t g_build = 0, g_up_ms = 0;   // of the kernel in here now
    uint64_t g_tried[8]; uint32_t g_ntried = 0;
    void tried(bool ok) {
        if (!g_build) return;
        for (auto& t : g_tried) if (t == g_build) { if (!ok) t = 0; return; }
        if (ok) g_tried[g_ntried++ % 8] = g_build;
    }

    int slen(const char* s) { int n = 0; while (s && s[n]) n++; return n; }
    bool seq(const char* a, const char* b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
    bool starts(const char* a, const char* b) { while (*b) if (*a++ != *b++) return false; return true; }
    uint32_t num(const char* s) { uint32_t v = 0; while (*s >= '0' && *s <= '9') v = v * 10 + (uint32_t)(*s++ - '0'); return v; }
    void scpy(char* d, const char* s, int cap) { int i = 0; while (s && s[i] && i < cap - 1) { d[i] = s[i]; i++; } d[i] = 0; }

    struct Out {
        char* b; int p, mx;
        void s(const char* t) { while (*t && p < mx - 1) b[p++] = *t++; b[p] = 0; }
        void n(uint64_t v) { char d[24]; int k = 0; if (!v) d[k++] = '0'; while (v) { d[k++] = (char)('0' + v % 10); v /= 10; } while (k && p < mx - 1) b[p++] = d[--k]; b[p] = 0; }
    };

    // guest memory stays while somebody holds it
    struct Hold {
        bool ok;
        Hold() { __atomic_add_fetch(&g_hold, 1, __ATOMIC_SEQ_CST); ok = __atomic_load_n(&g_live, __ATOMIC_SEQ_CST) != 0; }
        ~Hold() { __atomic_sub_fetch(&g_hold, 1, __ATOMIC_SEQ_CST); }
    };
    template <class T> bool peek(uint32_t off, T* v) { return GuestMemoryManager::ReadGuestPhys(g_chan + off, v, sizeof(T)); }
    template <class T> bool poke(uint32_t off, T v) { return GuestMemoryManager::WriteGuestPhys(g_chan + off, &v, sizeof(T)); }
    #define F(x) ((uint32_t)__builtin_offsetof(WorkChan, x))

    bool pid_alive(uint32_t pid) {
        if (!pid) return false;
        for (int i = 0; i < LINUX_MAX_PROCS; i++) {
            LinuxProcess* lp = LinuxSyscall::GetProcess(i);
            if (lp && lp->active && !lp->exited && lp->pid == pid) return true;
        }
        return false;
    }

    bool above_me(uint32_t pid) {
        LinuxProcess* p = LinuxSyscall::Current();
        for (int k = 0; p && k < 64; k++) {
            if (p->pid == pid) return true;
            const uint32_t up = p->ppid;
            p = nullptr;
            for (int i = 0; i < LINUX_MAX_PROCS && !p; i++) { LinuxProcess* q = LinuxSyscall::GetProcess(i); if (q && q->active && q->pid == up) p = q; }
        }
        return false;
    }

    // the job and everything it started, children first found through their parents
    int kill_tree(uint32_t root) {
        static uint8_t in[LINUX_MAX_PROCS];
        int n = 0;
        for (int i = 0; i < LINUX_MAX_PROCS; i++) {
            LinuxProcess* lp = LinuxSyscall::GetProcess(i);
            in[i] = lp && lp->active && !lp->exited && (lp->pid == root || lp->pgid == root) ? 1 : 0;
        }
        for (bool more = true; more;) {
            more = false;
            for (int i = 0; i < LINUX_MAX_PROCS; i++) {
                LinuxProcess* lp = LinuxSyscall::GetProcess(i);
                if (in[i] || !lp || !lp->active || lp->exited) continue;
                for (int k = 0; k < LINUX_MAX_PROCS; k++) {
                    LinuxProcess* pp = in[k] ? LinuxSyscall::GetProcess(k) : nullptr;
                    if (pp && pp->pid == lp->ppid) { in[i] = 1; more = true; break; }
                }
            }
        }
        for (int i = 0; i < LINUX_MAX_PROCS; i++) {
            LinuxProcess* lp = in[i] ? LinuxSyscall::GetProcess(i) : nullptr;
            if (!lp || !lp->active || lp->exited || (lp->task && lp->task->is_thread())) continue;
            LinuxSyscall::PostSignalIdx(i, 9); n++;
        }
        return n;
    }

    bool wait_off(uint32_t ms) {
        const uint64_t t0 = Timer::GetRealMs64();
        while (VMHost::GetState() != VMHost::VMH_OFF && VMHost::GetState() != VMHost::VMH_FAILED) {
            if (Timer::GetRealMs64() - t0 > ms) return false;
            Scheduler::SleepMs(20);
        }
        return true;
    }

    // the kernel reads and writes these files for whoever runs `vm work`: only what that program
    // could do itself. other systems' volumes, devices and /proc are out in any case
    bool outside(const char* path, char* canon) {
        if (path[0] != '/' || !AdminGate::CanonicalPath(path, canon, KVFS_MAX_PATH)) return true;
        return starts(canon, "/mnt/") || starts(canon, "/dev/") || starts(canon, "/proc/") || starts(canon, "/sys/") || starts(canon, "/system/dev/") || starts(canon, "/system/proc/");
    }
    bool bits(const char* path, uint32_t want, bool missing_ok) {
        KVFSStatInfo si;
        if (KVFS::StatInfo(path, &si, true) != KVFS_OK) return missing_ok;
        LinuxProcess* lp = LinuxSyscall::Current();
        if (!lp || lp->euid == 0) return true;
        return ((lp->euid == si.uid ? si.mode >> 6 : lp->egid == si.gid ? si.mode >> 3 : si.mode) & want) == want;
    }
    bool may_read(const char* path) {
        PathBuf c;
        if (!c.ok() || outside(path, c)) return false;
        return AdminGate::IsPrivileged() || bits(c, 4, false);
    }
    bool may_write(const char* path) {
        PathBuf c;
        if (!c.ok() || outside(path, c)) return false;
        return AdminGate::IsPrivileged() || (!AdminGate::PathNeedsElevation(path) && bits(c, 2, true));
    }

    void give(const char* path) { LinuxProcess* lp = LinuxSyscall::Current(); if (lp) KVFS::Chown(path, lp->euid, lp->egid); }   // written for the caller: the caller's file

    // a whole small file, 0 ended; nullptr when it is not there or not the caller's to read
    char* slurp(const char* path, int* n) {
        if (!may_read(path)) return nullptr;
        int sz = KVFS::GetFileSize(path);
        if (sz < 0 || sz > 4 << 20) return nullptr;
        char* b = (char*)KernelHeap::Alloc((size_t)sz + 1);
        if (!b) return nullptr;
        int r = sz ? KVFS::ReadFile(path, b, (uint32_t)sz) : 0;
        if (r < 0) { KernelHeap::Free(b); return nullptr; }
        b[r] = 0; *n = r;
        return b;
    }
}

bool WorkGuest::Tried(uint64_t build) { for (uint64_t t : g_tried) if (build && t == build) return true; return false; }
bool WorkGuest::Wanted() { return g_want != 0; }
void WorkGuest::Attach() { if (g_want) VNvme::Init(); }
void WorkGuest::SetChannel(uint64_t gpa) {
    g_chan = gpa; g_seq = 0; g_beat = 0; g_up = 0; g_beat_ms = Timer::GetRealMs64();
    __atomic_store_n(&g_live, gpa ? 1 : 0, __ATOMIC_SEQ_CST);
}
void WorkGuest::BeforeTeardown() {
    __atomic_store_n(&g_live, 0, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&g_hold, __ATOMIC_SEQ_CST)) Scheduler::SleepMs(1);
}
void WorkGuest::AfterTeardown() {
    if (!g_want) return;
    g_want = 0; g_chan = 0; g_up = 0;
    if (!g_end[0]) scpy(g_end, VMHost::LastError()[0] ? VMHost::LastError() : "it ended by itself", sizeof(g_end));
    // its own death counts against it, being ended does not
    if (!starts(g_end, "kwork") && !starts(g_end, "the session") && !g_latch) tried(false);
    g_build = 0; g_up_ms = 0;
    if (!seq(g_end, "kwork started another one") && (g_work.phase == W_USE || g_work.phase == W_START)) { Work w = {}; w.phase = starts(g_end, "kwork") || starts(g_end, "the session") || g_latch ? W_IDLE : W_CRASH; scpy(w.text, w.phase == W_CRASH ? "The new Kurono crashed, this one is fine" : "", sizeof(w.text)); g_work = w; }
    VNvme::Reset();
    if (!g_keep) WorkDisk::Close();          // `stop keep`: the next guest starts from the same disk
    SerialLogger::Log("[work] guest gone: "); SerialLogger::Log(g_end); SerialLogger::Log("\r\n");
}

void WorkGuest::Ending(const char* why) {
    if (!g_want || g_end[0]) return;
    scpy(g_end, seq(why, "guest rebooted") ? "its kernel panicked, or restarted the machine" : seq(why, "powered off") ? "it switched itself off" :
         seq(why, "crashed") ? "its cpu gave up (triple fault)" : why, sizeof(g_end));
}

void WorkGuest::Tick() {
    if (!g_want) return;
    const uint64_t now = Timer::GetRealMs64();
    if (now - g_tick_ms < 500) return;
    g_tick_ms = now;
    if (g_live && g_chan) {
        uint32_t b = 0, u = 0;
        if (peek(F(beat), &b) && b != g_beat) { g_beat = b; g_beat_ms = now; }
        if (g_up >= 2 && g_up_ms && now - g_up_ms > 20000) { g_up_ms = 0; tried(true); }
        if (peek(F(up), &u) && u != g_up) { g_up = u; if (u >= 2) g_up_ms = now; SerialLogger::Log(u >= 2 ? "[work] the guest's desktop is up\r\n" : "[work] the guest's agent is up\r\n"); }
    }
    if (g_owner && !pid_alive(g_owner)) {
        SerialLogger::Log("[work] the session that started the guest is over\r\n");
        scpy(g_end, "the session that started it is over", sizeof(g_end));
        g_owner = 0;
        VMHost::Kill();
    }
}

bool WorkGuest::HasLog() {
    if (!g_live || !g_chan) return false;
    uint32_t h = 0, t = 0;
    return peek(F(log_head), &h) && peek(F(log_tail), &t) && h != t;
}
int WorkGuest::TakeLog(char* b, int max) {
    if (!g_live || !g_chan) return 0;
    uint32_t h = 0, t = 0;
    if (!peek(F(log_head), &h) || !peek(F(log_tail), &t) || h == t) return 0;
    uint32_t n = h - t, at = t & (WORK_LOG_N - 1);
    if (n > WORK_LOG_N) { t = h - WORK_LOG_N; n = WORK_LOG_N; at = t & (WORK_LOG_N - 1); }
    if (n > (uint32_t)max) n = (uint32_t)max;
    if (n > WORK_LOG_N - at) n = WORK_LOG_N - at;
    if (!GuestMemoryManager::ReadGuestPhys(g_chan + WORK_LOG + at, b, n)) return 0;
    poke(F(log_tail), t + n);
    return (int)n;
}

int WorkGuest::Request(uint32_t op, uint32_t arg, const void* in, uint32_t in_len, void* out, uint32_t out_max, uint32_t timeout_ms, int* rc) {
    if (rc) *rc = -1;
    if (in_len > WORK_REQ_N) return -4;
    const uint64_t t0 = Timer::GetRealMs64();
    while (__atomic_exchange_n(&g_req_busy, 1u, __ATOMIC_ACQUIRE)) {
        if (Timer::GetRealMs64() - t0 > timeout_ms) return -3;
        Scheduler::SleepMs(2);
    }
    struct Free { ~Free() { __atomic_store_n(&g_req_busy, 0u, __ATOMIC_RELEASE); } } fr;
    const uint32_t gen = VMHost::Generation();
    uint32_t want = 0;
    {
        Hold h;
        if (!h.ok) return -1;
        uint32_t u = 0;
        if (!peek(F(up), &u) || !u) return -2;
        // an answer to a request nobody waits for any more must not be taken for ours
        want = ++g_seq;
        poke(F(req_op), op); poke(F(req_len), in_len); poke(F(req_arg), arg);
        if (in_len && !GuestMemoryManager::WriteGuestPhys(g_chan + WORK_REQ, in, in_len)) return -1;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        poke(F(req_seq), want);
    }
    for (int turn = 0;; turn++) {
        {
            Hold h;
            if (!h.ok || VMHost::Generation() != gen) return -5;
            uint32_t a = 0;
            if (peek(F(ans_seq), &a) && a == want) {
                int32_t r = 0; uint32_t n = 0;
                peek(F(ans_rc), &r); peek(F(ans_len), &n);
                if (n > WORK_ANS_N) n = WORK_ANS_N;
                if (n > out_max) n = out_max;
                if (n && out) GuestMemoryManager::ReadGuestPhys(g_chan + WORK_ANS, out, n);
                if (rc) *rc = r;
                return (int)n;
            }
        }
        if (Timer::GetRealMs64() - t0 > timeout_ms) return -3;
        Scheduler::SleepMs(turn < 50 ? 1 : 5);
    }
}

void WorkGuest::ScreenSize(int* w, int* h) { *w = (int)MB2Boot::FB_W; *h = (int)MB2Boot::FB_H; }
bool WorkGuest::Frame(uint32_t* dst, int w, int h, int stride, bool* changed) {
    Hold hd;
    const uint64_t fb = MB2Boot::FramebufferGPA();
    if (!hd.ok || !fb || w < 1 || h < 1) return false;
    // smaller than the screen: the middle of each block of pixels, up to 3 by 3 of them
    static uint32_t row[3][MB2Boot::FB_W];
    static volatile uint32_t busy = 0;
    if (__atomic_exchange_n(&busy, 1u, __ATOMIC_ACQUIRE)) return false;
    const int W = (int)MB2Boot::FB_W, H = (int)MB2Boot::FB_H;
    bool ok = true;
    uint32_t diff = 0;
    int ny = H / h; if (ny < 1) ny = 1; if (ny > 3) ny = 3;
    int nx = W / w; if (nx < 1) nx = 1; if (nx > 3) nx = 3;
    const uint32_t div = 65536u / (uint32_t)(nx * ny);
    for (int y = 0; y < h && ok; y++) {
        const int sy = (int)((int64_t)y * H / h);
        for (int k = 0; k < ny && ok; k++) ok = GuestMemoryManager::ReadGuestPhys(fb + (uint64_t)(sy + k < H ? sy + k : H - 1) * MB2Boot::FB_PITCH, row[k], MB2Boot::FB_PITCH);
        uint32_t* d = dst + (int64_t)y * stride;
        for (int x = 0; x < w; x++) {
            const int sx = (int)((int64_t)x * W / w);
            uint32_t v;
            if (nx * ny == 1) v = row[0][sx] | 0xFF000000u;
            else {
                uint32_t r = 0, g = 0, b = 0;
                for (int k = 0; k < ny; k++) for (int i = 0; i < nx; i++) { const uint32_t q = row[k][sx + i < W ? sx + i : W - 1]; r += (q >> 16) & 255; g += (q >> 8) & 255; b += q & 255; }
                v = 0xFF000000u | ((r * div) >> 16) << 16 | ((g * div) >> 16) << 8 | ((b * div) >> 16);
            }
            diff |= v ^ d[x]; d[x] = v;
        }
    }
    if (changed) *changed = diff != 0;
    __atomic_store_n(&busy, 0u, __ATOMIC_RELEASE);
    return ok;
}

bool WorkGuest::Running() { return g_want && VMHost::GetState() == VMHost::VMH_RUNNING; }
bool WorkGuest::Stopped() { return g_latch != 0; }
bool WorkGuest::Busy() { return pid_alive(g_job); }
uint32_t WorkGuest::Generation() { return g_gen; }
uint32_t WorkGuest::Session() { return g_owner_keep; }
void WorkGuest::Doing(Work* w) {
    while (__atomic_exchange_n(&g_work_lock, 1u, __ATOMIC_ACQUIRE)) __asm__ __volatile__("pause");
    *w = g_work;
    __atomic_store_n(&g_work_lock, 0u, __ATOMIC_RELEASE);
}
uint32_t WorkGuest::BeatAgeMs() { return (uint32_t)(Timer::GetRealMs64() - g_beat_ms); }
void WorkGuest::OwnerStop() {
    g_latch = 1;
    int n = g_job ? kill_tree(g_job) : 0;
    if (g_want) { scpy(g_end, "the owner pressed Stop", sizeof(g_end)); VMHost::Kill(); }
    while (__atomic_exchange_n(&g_work_lock, 1u, __ATOMIC_ACQUIRE)) __asm__ __volatile__("pause");
    g_work = {};
    __atomic_store_n(&g_work_lock, 0u, __ATOMIC_RELEASE);
    SerialLogger::Log("[work] stopped by the owner: guest off, "); SerialLogger::LogDec(n); SerialLogger::Log(" programs ended\r\n");
}
void WorkGuest::OwnerContinue() { g_latch = 0; SerialLogger::Log("[work] the owner lets it go on\r\n"); }

int WorkGuest::Command(int argc, const char** argv, char* out, int mx) {
    Out o{out, 0, mx};
    out[0] = 0;
    const char* sub = argc > 2 ? argv[2] : "state";
    auto end = [&](int st) { KuronoShell::SetExitStatus(st); return o.p; };
    if (seq(sub, "state")) {
        o.s("state="); o.s(!g_want ? "off" : VMHost::StateName());
        o.s("\nstopped_by_owner="); o.n((uint64_t)g_latch);
        o.s("\nend="); o.s(g_end);
        if (g_want) {
            uint32_t r, w, e; VNvme::Stats(&r, &w, &e);
            o.s("\nup="); o.n(g_up); o.s("\nbeat_age_ms="); o.n(BeatAgeMs()); o.s("\nuptime_ms="); o.n(VMHost::UptimeMs());
            o.s("\ndisk_reads="); o.n(r); o.s("\ndisk_writes="); o.n(w); o.s("\ndisk_errors="); o.n(e);
            o.s("\ndisk_mb="); o.n(WorkDisk::CowMb()); if (WorkDisk::CowFull()) o.s("\ndisk_full=1");
            o.s("\nram_mb="); o.n(GuestMemoryManager::ResidentBytes() >> 20);
            // what the guest leaves its cpu for, by vt-x exit reason
            o.s("\nexits=");
            uint32_t h[80];
            for (int i = 0; i < 80; i++) h[i] = g_hv_reason_hist[i];
            for (int k = 0; k < 7; k++) {
                int b = 0;
                for (int i = 1; i < 80; i++) if (h[i] > h[b]) b = i;
                if (!h[b]) break;
                if (k) o.s(" ");
                o.n((uint64_t)b); o.s(":"); o.n(h[b]); h[b] = 0;
            }
        }
        o.s("\n");
        return end(0);
    }
    if (seq(sub, "stop")) {
        if (!g_want) { o.s("no test guest\n"); return end(0); }
        scpy(g_end, "kwork stop", sizeof(g_end));
        g_keep = argc > 3 && seq(argv[3], "keep") ? 1 : 0;
        VMHost::Kill();
        bool ok = wait_off(10000);
        o.s(ok ? "off\n" : "it did not go off in 10 s\n");
        return end(ok ? 0 : 1);
    }
    // the work job's stop ends this process and its children.
    // vm work job PID [SESSION] [quiet]: quiet leaves the window closed when it is
    if (seq(sub, "job") && argc > 3) {
        if (g_latch) { o.s("the owner pressed Stop in the Workshop window; only the owner can let it go on\n"); return end(130); }
        // Stop kills this one: it has to be the caller or a parent of it
        if (!above_me(num(argv[3]))) { o.s("not a parent of this command\n"); return end(2); }
        g_job = num(argv[3]);
        if (argc > 4 && num(argv[4])) g_owner_keep = num(argv[4]);
        if (argc < 6) g_gen++;
        return end(0);
    }
    if (seq(sub, "say") && argc > 5) {
        Work w = {};
        w.phase = (int)num(argv[3]); w.done = (int)num(argv[4]); w.total = (int)num(argv[5]);
        int k = 0;
        for (int i = 6; i < argc; i++) { if (k && k < 94) w.text[k++] = ' '; for (const char* t = argv[i]; *t && k < 95; t++) w.text[k++] = *t; }
        while (__atomic_exchange_n(&g_work_lock, 1u, __ATOMIC_ACQUIRE)) __asm__ __volatile__("pause");
        g_work = w;
        __atomic_store_n(&g_work_lock, 0u, __ATOMIC_RELEASE);
        return end(g_latch ? 130 : 0);
    }
    if (g_latch) { o.s("the owner pressed Stop in the Workshop window; only the owner can let it go on\n"); return end(130); }
    if (seq(sub, "start") && argc > 3) {
        uint32_t ram = 1024, cpus = 1, cow = 256, owner = 0; const char* disk = nullptr; const char* cmdf = nullptr;
        for (int i = 4; i < argc; i++) {
            const char* a = argv[i];
            if (starts(a, "ram=")) ram = num(a + 4); else if (starts(a, "cpus=")) cpus = num(a + 5);
            else if (starts(a, "cow=")) cow = num(a + 4); else if (starts(a, "owner=")) owner = num(a + 6);
            else if (starts(a, "disk=")) disk = a + 5; else if (starts(a, "cmd=")) cmdf = a + 4;
            else { o.s("vm work start: what is "); o.s(a); o.s("?\n"); return end(2); }
        }
        if (PCIPassthrough::ReservedCount() > 0) { o.s("a device is reserved for a guest on this start; the test guest would get it\n"); return end(3); }
        if (!may_read(argv[3])) { o.s("cannot read the kernel "); o.s(argv[3]); o.s("\n"); return end(2); }
        const uint32_t free_mb = (uint32_t)(PMM::GetFreeMemory() >> 20);
        if (ram < 512) ram = 512;
        if (ram > free_mb / 4 && ram > 768) ram = free_mb / 4 > 768 ? free_mb / 4 : 768;
        if (free_mb < ram + 512) { o.s("too little free memory for a test guest: "); o.n(free_mb); o.s(" MB\n"); return end(3); }
        if (VMHost::GetState() != VMHost::VMH_OFF && VMHost::GetState() != VMHost::VMH_FAILED) {
            if (!g_want) { o.s("another guest is running (kguest stop ends it); there can be one at a time\n"); return end(3); }
            scpy(g_end, "kwork started another one", sizeof(g_end));
            VMHost::Kill();
            if (!wait_off(10000)) { o.s("the last test guest does not go off\n"); return end(3); }
        }
        char why[160]; int n = 0;
        g_keep = 0;
        if (disk && seq(disk, "keep")) {
            if (!WorkDisk::IsOpen()) { o.s("no kept disk\n"); return end(2); }
        } else if (disk) {
            char* l = slurp(disk, &n);
            if (!l) { o.s("no disk list "); o.s(disk); o.s("\n"); return end(2); }
            bool ok = WorkDisk::Open(l, cow, may_read, why, sizeof(why));
            KernelHeap::Free(l);
            if (!ok) { o.s("test disk: "); o.s(why); o.s("\n"); return end(3); }
        }
        char* cl = cmdf ? slurp(cmdf, &n) : nullptr;
        if (!disk) WorkDisk::Close();
        for (int i = 0; cl && cl[i]; i++) if (cl[i] == '\n' || cl[i] == '\r') cl[i] = ' ';
        for (int i = 0; i < 80; i++) g_hv_reason_hist[i] = 0;
        g_build = HotSwap::BuildOf(argv[3]); g_up_ms = 0;
        g_end[0] = 0; g_want = 1; g_owner = owner; if (owner) g_owner_keep = owner; g_gen++;
        VMHost::StopOnReboot(true);                  // a crash restarts it: that is the end of this guest
        bool ok = VMHost::StartKurono(argv[3], ram, cl ? cl : "kurono.autologin=1", (int)cpus);
        if (cl) KernelHeap::Free(cl);
        const uint64_t t0 = Timer::GetRealMs64();
        while (ok && VMHost::GetState() != VMHost::VMH_RUNNING && Timer::GetRealMs64() - t0 < 60000) {
            if (VMHost::GetState() == VMHost::VMH_FAILED) ok = false;
            Scheduler::SleepMs(20);
        }
        if (!ok || VMHost::GetState() != VMHost::VMH_RUNNING) {
            o.s("the guest did not start: "); o.s(VMHost::LastError()); o.s("\n");
            if (g_want) { g_want = 0; WorkDisk::Close(); }
            return end(3);
        }
        o.s("started, "); o.n(ram); o.s(" MB, "); o.n(cpus); o.s(" cpu\n");
        return end(0);
    }
    if (seq(sub, "snap") && argc > 3) {
        if (!may_write(argv[3])) { o.s("cannot write "); o.s(argv[3]); o.s("\n"); return end(2); }
        Hold h;
        char msg[96];
        if (!h.ok) { o.s("no test guest\n"); return end(4); }
        int n = VMHost::SnapKurono(argv[3], msg, sizeof(msg));
        if (n <= 0) { o.s(msg); o.s("\n"); return end(3); }
        give(argv[3]);
        return end(0);
    }
    // vm work pixels X Y W H STEP FILE: rgb bytes of every STEP-th row, for a test that compares
    if (seq(sub, "pixels") && argc > 8) {
        if (!may_write(argv[8])) { o.s("cannot write "); o.s(argv[8]); o.s("\n"); return end(2); }
        const int x = (int)num(argv[3]), y = (int)num(argv[4]); int w = (int)num(argv[5]), h = (int)num(argv[6]); const int step = (int)num(argv[7]) > 0 ? (int)num(argv[7]) : 1;
        const int W = (int)MB2Boot::FB_W, H = (int)MB2Boot::FB_H;
        if (x + w > W) w = W - x;
        if (y + h > H) h = H - y;
        if (w <= 0 || h <= 0) { o.s("outside the screen\n"); return end(2); }
        const uint32_t rows = (uint32_t)((h + step - 1) / step), size = rows * (uint32_t)w * 3;
        uint8_t* b = (uint8_t*)KernelHeap::Alloc(size);
        uint32_t* r = (uint32_t*)KernelHeap::Alloc((size_t)w * 4);
        bool ok = b && r;
        {
            Hold hd;
            const uint64_t fb = MB2Boot::FramebufferGPA();
            if (ok && !hd.ok) { KernelHeap::Free(b); KernelHeap::Free(r); o.s("no test guest\n"); return end(4); }
            for (uint32_t k = 0; k < rows && ok; k++) {
                ok = GuestMemoryManager::ReadGuestPhys(fb + (uint64_t)(y + (int)k * step) * MB2Boot::FB_PITCH + (uint64_t)x * 4, r, (uint32_t)w * 4);
                uint8_t* d = b + (size_t)k * (size_t)w * 3;
                for (int i = 0; i < w; i++) { d[i * 3] = (uint8_t)(r[i] >> 16); d[i * 3 + 1] = (uint8_t)(r[i] >> 8); d[i * 3 + 2] = (uint8_t)r[i]; }
            }
        }
        if (ok) { ok = KVFS::WriteFile(argv[8], b, size) == KVFS_OK; give(argv[8]); }
        if (b) KernelHeap::Free(b);
        if (r) KernelHeap::Free(r);
        return end(ok ? 0 : 3);
    }
    // vm work do OP ARG in=FILE out=FILE t=SECS: the scripts' way into the guest
    if (seq(sub, "do") && argc > 4) {
        const uint32_t op = num(argv[3]), arg = num(argv[4]);
        const char* inf = nullptr; const char* outf = nullptr; uint32_t secs = 20; int n = 0;
        for (int i = 5; i < argc; i++) {
            if (starts(argv[i], "in=")) inf = argv[i] + 3; else if (starts(argv[i], "out=")) outf = argv[i] + 4; else if (starts(argv[i], "t=")) secs = num(argv[i] + 2);
        }
        if (outf && !may_write(outf)) { o.s("cannot write "); o.s(outf); o.s("\n"); return end(2); }
        char* in = inf ? slurp(inf, &n) : nullptr;
        if (inf && !in) { o.s("cannot read "); o.s(inf); o.s("\n"); return end(2); }
        char* ans = (char*)KernelHeap::Alloc(WORK_ANS_N + 1);
        int rc = -1, r = ans ? Request(op, arg, in, (uint32_t)n, ans, WORK_ANS_N, secs * 1000, &rc) : -4;
        if (in) KernelHeap::Free(in);
        if (r >= 0) {
            ans[r] = 0;
            if (outf) { KVFS::WriteFile(outf, ans, (uint32_t)r); give(outf); } else o.s(ans);
        }
        if (ans) KernelHeap::Free(ans);
        if (r == -1) { o.s("no test guest\n"); return end(4); }
        if (r == -2) { o.s("the guest has not started its agent yet\n"); return end(3); }
        if (r == -3) { o.s("no answer from the guest in time\n"); return end(3); }
        if (r == -5) { o.s("the guest died: "); o.s(g_end); o.s("\n"); return end(5); }
        if (r < 0) { o.s("request too big\n"); return end(2); }
        // the guest's own status on a line of its own: exit codes above 125 mean something else
        o.s("rc="); if (rc < 0) { o.s("-"); rc = -rc; } o.n((uint64_t)rc); o.s("\n");
        return end(0);
    }
    o.s("usage: vm work state | start ELF [disk=LIST] [cmd=FILE] [ram=MB] [cpus=N] [owner=PID] | do OP ARG [in=F] [out=F] [t=SECS] | snap PNG | stop\n");
    return end(2);
}

// end of file.
