// freezerec: see freezerec.h.
#include "freezerec.h"
#include "../kernel/kcrash.h"
#include "../kernel/vmm.h"
#include "../kernel/pmm.h"
#include "../kernel/elf_loader.h"
#include "../kernel/userspace.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../drivers/usb.h"   // WaitingForStick
#include "../drivers/rtc.h"
#include "../drivers/nvme.h"
#include "../drivers/disklog.h"
#include "../drivers/cpu_detect.h"
#include "../hal/hal.h"
#include "../proc/smp.h"
#include "../proc/scheduler.h"
#include "../proc/lockcheck.h"
#include "../proc/kernel_processes.h"
#include "../linux/linux_syscall.h"
#include "../security/ksa.h"
#include "../kernel/kld_ioapic.h"
#include "freeze.h"
#include "../hotswap/hotswap.h"

extern "C" uint8_t kernel_text_start;
extern "C" uint8_t kernel_text_end;
// proc/lockcheck.cpp: the locks a cpu holds by lockcheck side table (when on)
int LockCheckPanicHeld(uint32_t cpu, char* out, int cap);

volatile int  g_freezetest_mode = 0;
volatile bool g_freeze_test_allspin = false;

namespace FreezeTest {
__attribute__((noinline)) void SpinCliLoop() {
    __asm__ __volatile__("cli" ::: "memory");
    for (;;) __asm__ __volatile__("pause");
}
__attribute__((noinline)) void AllCpuSpinLoop() {
    __asm__ __volatile__("cli" ::: "memory");
    for (;;) __asm__ __volatile__("pause");
}
__attribute__((noinline)) void HoldKlsSpin(uint64_t until_ms) {
    while (Timer::GetRealMs64() < until_ms) {
        for (int i = 0; i < 4096; i++) __asm__ __volatile__("pause");
    }
}
__attribute__((noinline)) void DesktopSleepForever() {
    for (;;) Scheduler::SleepMs(1000000);
}
}

namespace FreezeRec {
namespace {

constexpr uint32_t HARD_HANG_MS     = 10000;   // timer tick stopped
constexpr uint32_t KERNEL_HOLD_MS   = 10000;   // kls held
constexpr uint32_t DESKTOP_FRAME_MS = 10000;   // desktop loop did not advance
constexpr uint32_t POLL_GAP_RESET_MS = 5000;   // monitor itself was paused
constexpr uint32_t NMI_WAIT_MS      = 250;
constexpr uint32_t ALL_GRACE_MS     = 200;
constexpr uint32_t ALL_STUCK_MS     = 6000;    // every cpu's tick stopped
constexpr uint32_t HPET_PET_MS      = 500;
constexpr uint32_t RESTART_WAIT_MS  = 12000;
constexpr uint32_t PMU_PERIOD_MS    = 2000;
constexpr uint32_t RECORD_LIMIT_MS  = 1500;
constexpr uint64_t PMU_STAT_BIT     = 1ULL << 32;

struct CpuRec {
    volatile uint64_t ticks;
    volatile uint64_t last_tick_tsc;
    volatile uint64_t last_timer_rip;
    volatile uint64_t last_timer_rsp;
    volatile uint64_t last_timer_cs;
    volatile uint32_t last_vec;
    volatile uint64_t last_irq_rip;
    volatile uint8_t  in_timer;
    volatile uint8_t  nmi_in_timer;
    volatile uint32_t answered_seq;
    volatile uint64_t nmi_rip, nmi_rsp, nmi_rbp, nmi_cs, nmi_rflags, nmi_cr3;
    volatile uint64_t nmi_rax, nmi_rbx, nmi_rcx, nmi_rdx, nmi_rsi, nmi_rdi;
};

CpuRec g_cpu[SMP_MAX_CPUS];
volatile uint32_t g_nmi_seq = 0;
volatile uint32_t g_nmi_expect[SMP_MAX_CPUS];
bool g_enabled = true;
bool g_restart = false;
// the counter is off without kurono.freeze.pmu=1. no vm here has one, so it first ran on a
// laptop and stopped the boot there.
bool g_pmu_want = false;
uint64_t g_fixed_mask = 0;   // the bits the fixed counter really has
bool g_armed = false;
volatile bool g_pmu_enabled = false;
volatile bool g_nmi_timer_mode = false;
volatile bool g_allstuck_busy = false;
bool g_allstuck_reported = false;
volatile uint32_t g_recording = 0;
volatile uint32_t g_record_count = 0;
volatile uint32_t g_poll_busy = 0;
uint64_t g_arm_ms = 0;
uint64_t g_test_desktop_rip = 0;
bool g_test_desktop_started = false;

uint64_t g_seen_ticks[SMP_MAX_CPUS];
uint64_t g_unchanged_since[SMP_MAX_CPUS];
uint32_t g_tick_reported_mask = 0;
uint32_t g_kls_reported_owner = 0xFFFFFFFFu;
uint64_t g_kls_reported_hold = 0;
uint32_t g_desktop_reported_frame = 0;
uint64_t g_last_record_ms = 0;
bool g_have_record = false;
uint64_t g_last_poll_ms = 0;
bool g_poll_init = false;

inline uint64_t rdtsc() {
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}
inline uint64_t rdmsr(uint32_t msr) {
    uint32_t lo, hi;
    __asm__ __volatile__("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}
inline void wrmsr(uint32_t msr, uint64_t v) {
    __asm__ __volatile__("wrmsr" : : "a"((uint32_t)v), "d"((uint32_t)(v >> 32)), "c"(msr));
}
inline uint64_t read_cr3() {
    uint64_t v;
    __asm__ __volatile__("movq %%cr3, %0" : "=r"(v));
    return v;
}
inline uint64_t tsc_per_ms() {
    static uint64_t per = 0;
    if (!per) {
        uint64_t f = CPUDetect::GetInfo().frequency.tsc_frequency;
        per = f / 1000ull;
        if (per < 1) per = 1;
    }
    return per;
}
inline void cpuid_count(uint32_t leaf, uint32_t sub, uint32_t* a, uint32_t* b, uint32_t* c, uint32_t* d) {
    __asm__ __volatile__("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d) : "a"(leaf), "c"(sub));
}
void rearm_pmu() {
    if (!__atomic_load_n(&g_pmu_enabled, __ATOMIC_ACQUIRE)) return;
    uint64_t period = tsc_per_ms() * (uint64_t)PMU_PERIOD_MS;
    if (!period) period = 1000000ull;
    // bits above the counter's width are reserved: real hardware answers them with #GP
    wrmsr(0x309, (uint64_t)(0 - (int64_t)period) & g_fixed_mask);   // IA32_FIXED_CTR0
}
// the alarm for every cpu being stuck: one hpet timer whose message is an nmi for cpu 0.
// any cpu's timer tick moves it on twice a second, so it goes off only when no cpu has
// ticked for ALL_STUCK_MS; nothing happens on a healthy system.
constexpr uint64_t HPET_BASE = 0xFED00000ull;
int g_hpet_n = -1;                     // which timer, -1 = none
bool g_hpet_64 = false, g_hpet_want = true;
uint64_t g_hpet_ticks = 0;             // ALL_STUCK_MS in hpet ticks
volatile uint64_t g_hpet_pet_tsc = 0;
inline uint64_t hp_r(uint32_t o) { return *(volatile uint64_t*)(uintptr_t)(HPET_BASE + o); }
inline void hp_w(uint32_t o, uint64_t v) { *(volatile uint64_t*)(uintptr_t)(HPET_BASE + o) = v; }
void hpet_push() {
    const uint64_t at = hp_r(0xF0) + g_hpet_ticks;
    hp_w(0x108u + 0x20u * (uint32_t)g_hpet_n, g_hpet_64 ? at : (at & 0xFFFFFFFFull));
}
void hpet_start() {
    if (!g_hpet_want || g_hpet_n >= 0) return;
    const uint64_t cap = hp_r(0);
    const uint32_t fs = (uint32_t)(cap >> 32);
    const char* why = nullptr;
    const uint64_t cfg = hp_r(0x10);
    if (!cap || cap == ~0ull || !(cap & 0xFF) || fs < 1000u || fs > 100000000u) why = "no hpet";
    else if (cfg & 2ull) why = "hpet in legacy mode";
    int n = -1;
    if (!why) {
        const int cnt = (int)((cap >> 8) & 31u) + 1;
        for (int i = cnt - 1; i >= 0; i--) {            // from the end: the first ones are the popular ones
            const uint64_t t = hp_r(0x100u + 0x20u * (uint32_t)i);
            if ((t & (1ull << 15)) && !(t & (1ull << 2))) { n = i; break; }
        }
        if (n < 0) why = "no free hpet timer that sends messages";
    }
    PerCpu* p0 = SMP::ByIndex(0);
    if (!why && (!p0 || p0->apic_id > 254u)) why = "cpu 0 has a wide apic id";
    if (!why) {
        const uint32_t o = 0x100u + 0x20u * (uint32_t)n;
        g_hpet_64 = (hp_r(o) & (1ull << 5)) != 0 && (cap & (1ull << 13)) != 0;
        g_hpet_ticks = (uint64_t)(ALL_STUCK_MS + 500u) * 1000000000000ull / fs;
        if (!g_hpet_64 && g_hpet_ticks > 0x7FFFFFFFull) why = "hpet too fast";
        else {
            hp_w(o + 0x10u, ((0xFEE00000ull | ((uint64_t)p0->apic_id << 12)) << 32) | 0x400ull);   // delivery mode nmi
            if (!(cfg & 1ull)) hp_w(0x10, cfg | 1ull);
            g_hpet_n = n;
            hpet_push();
            // one shot, edge, message delivery, interrupt on
            uint64_t t = hp_r(o) & ~((1ull << 1) | (1ull << 3) | (1ull << 8));
            hp_w(o, t | (1ull << 14) | (1ull << 2));
            if (!(hp_r(o) & (1ull << 14))) { hp_w(o, hp_r(o) & ~(1ull << 2)); g_hpet_n = -1; why = "the hpet timer refuses messages"; }
        }
    }
    if (why) { SerialLogger::Log("[freeze] alarm for all cpus stuck: off, "); SerialLogger::Log(why); SerialLogger::Log("\r\n"); return; }
    SerialLogger::Log("[freeze] alarm for all cpus stuck: hpet timer "); SerialLogger::LogDec(g_hpet_n);
    SerialLogger::Log(g_hpet_64 ? " (64 bit), " : " (32 bit), "); SerialLogger::LogDec((int)ALL_STUCK_MS);
    SerialLogger::Log(" ms without a tick on any cpu\r\n");
}
void hpet_pet() {                                        // from any cpu's tick
    if (g_hpet_n < 0) return;
    uint64_t last = __atomic_load_n(&g_hpet_pet_tsc, __ATOMIC_RELAXED);
    const uint64_t now = rdtsc();
    if (now - last < (uint64_t)HPET_PET_MS * tsc_per_ms() && now >= last) return;
    if (__atomic_compare_exchange_n(&g_hpet_pet_tsc, &last, now, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) hpet_push();
}
bool is_online(uint32_t c) {
    if (c >= SMP_MAX_CPUS) return false;
    PerCpu* pc = SMP::ByIndex(c);
    return pc && __atomic_load_n(&pc->online, __ATOMIC_ACQUIRE) != 0;
}
uint32_t online_cpus() {
    uint32_t n = SMP::CpuCount();
    if (n > SMP_MAX_CPUS) n = SMP_MAX_CPUS;
    return n;
}
void capture_probe(uint32_t cpu, InterruptFrame* f, uint32_t seq) {
    CpuRec* r = &g_cpu[cpu];
    r->nmi_rip = f->rip;
    r->nmi_rsp = f->rsp;
    r->nmi_rbp = f->rbp;
    r->nmi_cs = f->cs;
    r->nmi_rflags = f->rflags;
    r->nmi_cr3 = read_cr3();
    r->nmi_rax = f->rax; r->nmi_rbx = f->rbx; r->nmi_rcx = f->rcx;
    r->nmi_rdx = f->rdx; r->nmi_rsi = f->rsi; r->nmi_rdi = f->rdi;
    r->nmi_in_timer = r->in_timer;
    __atomic_store_n(&r->answered_seq, seq, __ATOMIC_RELEASE);
}
void capture_self(uint32_t cpu, InterruptFrame* f) {
    CpuRec* r = &g_cpu[cpu];
    r->nmi_rip = f->rip;
    r->nmi_rsp = f->rsp;
    r->nmi_rbp = f->rbp;
    r->nmi_cs = f->cs;
    r->nmi_rflags = f->rflags;
    r->nmi_cr3 = read_cr3();
    r->nmi_rax = f->rax; r->nmi_rbx = f->rbx; r->nmi_rcx = f->rcx;
    r->nmi_rdx = f->rdx; r->nmi_rsi = f->rsi; r->nmi_rdi = f->rdi;
}

uint32_t scan_stack(uint64_t cr3, uint64_t rsp, uint64_t* out, uint32_t max) {
    uint64_t ts = (uint64_t)(uintptr_t)&kernel_text_start;
    uint64_t te = (uint64_t)(uintptr_t)&kernel_text_end;
    if (!ts || te <= ts || !out || !max) return 0;
    uint64_t sp = rsp & ~7ull;
    uint64_t hi = sp >> 47;
    if (!(hi == 0 || hi == 0x1FFFFu) || sp < 0x1000) return 0;
    uint64_t root = cr3 & 0x000FFFFFFFFFF000ull;
    if (!root) root = read_cr3() & 0x000FFFFFFFFFF000ull;
    uint32_t n = 0;
    uint64_t page = ~0ull;
    for (int w = 0; w < 512 && n < max; w++, sp += 8) {
        if ((sp & ~0xFFFull) != page) {
            page = sp & ~0xFFFull;
            if (!KernelVMM::QueryMappingInAddressSpace(root, page)) break;
        }
        uint64_t v = *(const volatile uint64_t*)(uintptr_t)sp;
        if (v >= ts && v < te) out[n++] = v;
    }
    return n;
}

struct RecCtx {
    const char* reason;
    uint32_t main_cpu;
    bool from_nmi;
    const InterruptFrame* self_frame;
    const char* task_override;
    uint32_t pid_override;
    bool has_rip_override;
    uint64_t rip_override;
    bool has_stack_override;
    uint64_t stack_override[24];
    uint32_t stack_override_n;
};

bool record_freeze(const RecCtx& ctx) {
    if (!ctx.reason) return false;
    uint32_t e = 0;
    if (!__atomic_compare_exchange_n(&g_recording, &e, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return false;
    bool raw = false;
    if (ctx.from_nmi) { SerialLogger::SetPanicRaw(true); raw = true; }

    uint32_t self_cpu = ctx.from_nmi ? ctx.main_cpu : SMP::CpuIndex();
    if (self_cpu >= SMP_MAX_CPUS) self_cpu = 0;
    uint32_t seq = __atomic_add_fetch(&g_nmi_seq, 1u, __ATOMIC_ACQ_REL);
    uint32_t ncpu = online_cpus();
    for (uint32_t c = 0; c < ncpu; c++)
        if (c != self_cpu && is_online(c)) __atomic_store_n(&g_nmi_expect[c], seq, __ATOMIC_RELEASE);
    SMP::SendNmiToOnlineExceptSelf();

    uint64_t t0 = rdtsc();
    uint64_t wait = (uint64_t)NMI_WAIT_MS * tsc_per_ms();
    for (;;) {
        bool pending = false;
        for (uint32_t c = 0; c < ncpu; c++) {
            if (c == self_cpu || !is_online(c)) continue;
            if (__atomic_load_n(&g_cpu[c].answered_seq, __ATOMIC_ACQUIRE) != seq) { pending = true; break; }
        }
        if (!pending || rdtsc() - t0 >= wait) break;
        __asm__ __volatile__("pause");
    }
    for (uint32_t c = 0; c < ncpu; c++)
        if (__atomic_load_n(&g_nmi_expect[c], __ATOMIC_ACQUIRE) == seq)
            __atomic_store_n(&g_nmi_expect[c], 0, __ATOMIC_RELEASE);

    uint64_t l_rip[SMP_MAX_CPUS], l_rsp[SMP_MAX_CPUS], l_rbp[SMP_MAX_CPUS];
    uint64_t l_cs[SMP_MAX_CPUS], l_cr3[SMP_MAX_CPUS];
    bool l_nmi[SMP_MAX_CPUS];
    for (uint32_t c = 0; c < ncpu; c++) {
        l_rip[c] = l_rsp[c] = l_rbp[c] = l_cs[c] = l_cr3[c] = 0;
        l_nmi[c] = false;
        if (!is_online(c)) continue;
        if (c == self_cpu) {
            if (ctx.self_frame) {
                l_rip[c] = ctx.self_frame->rip; l_rsp[c] = ctx.self_frame->rsp;
                l_rbp[c] = ctx.self_frame->rbp; l_cs[c] = ctx.self_frame->cs;
                l_cr3[c] = read_cr3(); l_nmi[c] = true;
            } else {
                uint64_t rsp, rbp;
                __asm__ __volatile__("movq %%rsp, %0" : "=r"(rsp));
                __asm__ __volatile__("movq %%rbp, %0" : "=r"(rbp));
                l_rip[c] = (uint64_t)(uintptr_t)__builtin_return_address(0);
                l_rsp[c] = rsp; l_rbp[c] = rbp; l_cs[c] = 0x08;
                l_cr3[c] = read_cr3(); l_nmi[c] = true;
            }
        } else if (__atomic_load_n(&g_cpu[c].answered_seq, __ATOMIC_ACQUIRE) == seq) {
            l_rip[c] = g_cpu[c].nmi_rip; l_rsp[c] = g_cpu[c].nmi_rsp;
            l_rbp[c] = g_cpu[c].nmi_rbp; l_cs[c] = g_cpu[c].nmi_cs;
            l_cr3[c] = g_cpu[c].nmi_cr3; l_nmi[c] = true;
            // an NMI that landed inside the timer handler interrupted the handler,
            // not the frozen code: keep the code the last tick saw instead.
            if (g_cpu[c].nmi_in_timer && g_cpu[c].last_timer_rip && (g_cpu[c].last_timer_cs & 3) == 0)
                l_rip[c] = g_cpu[c].last_timer_rip;
        } else {
            l_rip[c] = g_cpu[c].last_timer_rip; l_rsp[c] = g_cpu[c].last_timer_rsp;
            l_cs[c] = g_cpu[c].last_timer_cs; l_cr3[c] = 0; l_nmi[c] = false;
        }
    }
    uint32_t main_cpu = ctx.main_cpu;
    if (main_cpu >= SMP_MAX_CPUS) main_cpu = self_cpu;
    uint64_t main_rip = ctx.has_rip_override ? ctx.rip_override : l_rip[main_cpu];
    uint64_t main_rsp = l_rsp[main_cpu];
    uint64_t main_rbp = l_rbp[main_cpu];
    uint64_t main_cs  = l_cs[main_cpu];
    uint64_t main_rflags = 0, main_rax = 0, main_rbx = 0, main_rcx = 0, main_rdx = 0, main_rsi = 0, main_rdi = 0;
    if (main_cpu == self_cpu) {
        if (ctx.self_frame) {
            main_rflags = ctx.self_frame->rflags; main_rax = ctx.self_frame->rax; main_rbx = ctx.self_frame->rbx;
            main_rcx = ctx.self_frame->rcx; main_rdx = ctx.self_frame->rdx; main_rsi = ctx.self_frame->rsi; main_rdi = ctx.self_frame->rdi;
        }
    } else if (l_nmi[main_cpu]) {
        main_rflags = g_cpu[main_cpu].nmi_rflags; main_rax = g_cpu[main_cpu].nmi_rax;
        main_rbx = g_cpu[main_cpu].nmi_rbx; main_rcx = g_cpu[main_cpu].nmi_rcx;
        main_rdx = g_cpu[main_cpu].nmi_rdx; main_rsi = g_cpu[main_cpu].nmi_rsi;
        main_rdi = g_cpu[main_cpu].nmi_rdi;
    }

    static char rec[KPanicLog::SLOT_BYTES];
    KPanicLog::Buf o{rec, 0, sizeof(rec)};
    KPanicLog::Header(o, "FREEZE");
    o.s("build "); o.x16(KPanicLog::BuildId()); o.c('\n');
    RTC::Date rd; RTC::Time rt;
    o.s("time ");
    if (RTC::ReadDateTime(rd, rt) && rd.year > 2000) {
        o.u(rd.year); o.c('-'); if (rd.mon < 10) o.c('0'); o.u(rd.mon); o.c('-'); if (rd.dom < 10) o.c('0'); o.u(rd.dom);
        o.c(' '); if (rt.h < 10) o.c('0'); o.u(rt.h); o.c(':'); if (rt.m < 10) o.c('0'); o.u(rt.m); o.c(':'); if (rt.s < 10) o.c('0'); o.u(rt.s);
    } else o.s("unknown");
    uint64_t up = Timer::GetRealMs64();
    o.s(" uptime "); o.u(up / 1000); o.c('.'); o.u((up / 100) % 10); o.s(" s\n");
    o.s("reason "); o.s(ctx.reason); o.c('\n');
    o.s("cpu "); o.u(main_cpu); o.c('\n');

    char main_name[33]; main_name[0] = 0; uint32_t main_pid = 0;
    if (ctx.task_override) {
        int k = 0; while (ctx.task_override[k] && k < 32) { main_name[k] = ctx.task_override[k]; k++; }
        main_name[k] = 0; main_pid = ctx.pid_override;
    } else {
        PerCpu* pc = SMP::ByIndex(main_cpu);
        Process* p = (main_cpu == 0) ? Scheduler::current_process : (pc ? __atomic_load_n(&pc->current, __ATOMIC_ACQUIRE) : nullptr);
        if (p) {
            int k = 0; while (p->name[k] && k < 32) { main_name[k] = p->name[k]; k++; }
            main_name[k] = 0; main_pid = p->pid;
        }
    }
    o.s("process "); if (main_name[0]) o.s(main_name); else o.s("(none)"); o.s(" pid "); o.u(main_pid); o.c('\n');
    o.s("rip "); o.x(main_rip); o.s(" cs "); o.x(main_cs); o.s(" rflags "); o.x(main_rflags);
    o.s(" rsp "); o.x(main_rsp); o.s(" rbp "); o.x(main_rbp); o.c('\n');
    o.s("regs rax="); o.x(main_rax); o.s(" rbx="); o.x(main_rbx); o.s(" rcx="); o.x(main_rcx);
    o.s(" rdx="); o.x(main_rdx); o.s(" rsi="); o.x(main_rsi); o.s(" rdi="); o.x(main_rdi); o.c('\n');

    uint32_t kowner = LinuxSyscall::KlsOwnerCpu();
    uint64_t khold = (kowner != 0xFFFFFFFFu) ? LinuxSyscall::KlsHoldMs(kowner) : 0;
    o.s("kls ");
    if (kowner == 0xFFFFFFFFu) o.s("owner none");
    else { o.s("owner "); o.u(kowner); o.s(" held_ms "); o.u(khold); }
    o.s(" waiters_mask "); o.x(LinuxSyscall::KlsWaitingMask()); o.c('\n');
    for (uint32_t c = 0; c < ncpu; c++) {
        if (!is_online(c)) continue;
        char held[96]; held[0] = 0;
        int nh = LockCheckPanicHeld(c, held, sizeof(held));
        if (nh) { o.s("locks cpu "); o.u(c); o.c(' '); o.s(held); o.c('\n'); }
    }

    uint64_t main_stack[24]; uint32_t main_stack_n = 0;
    if (ctx.has_stack_override) {
        main_stack_n = ctx.stack_override_n;
        if (main_stack_n > 24) main_stack_n = 24;
        for (uint32_t i = 0; i < main_stack_n; i++) main_stack[i] = ctx.stack_override[i];
    } else if (main_rsp) {
        main_stack_n = scan_stack(l_cr3[main_cpu], main_rsp, main_stack, 24);
    }

    for (uint32_t c = 0; c < ncpu; c++) {
        if (!is_online(c)) continue;
        uint64_t age = (rdtsc() - g_cpu[c].last_tick_tsc) / tsc_per_ms();
        if (o.p > 4300) break;
        o.s("cpuinfo "); o.u(c); o.s(" tick_age_ms "); o.u(age);
        o.s(" vec "); o.u(g_cpu[c].last_vec); o.s(" last_irq_rip "); o.x(g_cpu[c].last_irq_rip);
        o.s(" last_timer_rip "); o.x(g_cpu[c].last_timer_rip);
        o.s(" nmi "); o.u(l_nmi[c] ? 1 : 0);
        o.s(" rip "); o.x(l_rip[c]); o.s(" rsp "); o.x(l_rsp[c]); o.s(" cs "); o.x(l_cs[c]);
        char nm[33]; nm[0] = 0; uint32_t pid = 0;
        PerCpu* pc = SMP::ByIndex(c);
        Process* p = (c == 0) ? Scheduler::current_process : (pc ? __atomic_load_n(&pc->current, __ATOMIC_ACQUIRE) : nullptr);
        if (p) { int k = 0; while (p->name[k] && k < 32) { nm[k] = p->name[k]; k++; } nm[k] = 0; pid = p->pid; }
        o.s(" task \""); o.s(nm); o.s("\" pid "); o.u(pid);
        o.s(" waiting_kls "); o.u((LinuxSyscall::KlsWaitingMask() >> (c & 31u)) & 1u);
        o.c('\n');
        uint64_t st[4];
        uint32_t sn = (c == main_cpu && ctx.has_stack_override) ? 0
                    : (l_rsp[c] ? scan_stack(l_cr3[c], l_rsp[c], st, 4) : 0);
        if (sn) {
            o.s("cstack "); o.u(c);
            for (uint32_t k = 0; k < sn; k++) { o.c(' '); o.x(st[k]); }
            o.c('\n');
        }
    }
    o.s("stack");
    for (uint32_t i = 0; i < main_stack_n; i++) { o.c(' '); o.x(main_stack[i]); }
    o.c('\n');
    o.s("log\n");
    KPanicLog::LogTail(o, 40);
    bool disk = KPanicLog::CommitFreeze(rec, o.p, RECORD_LIMIT_MS);
    __atomic_add_fetch(&g_record_count, 1u, __ATOMIC_RELAXED);
    g_have_record = true;
    g_last_record_ms = Timer::GetRealMs64();
    SerialLogger::Log("[freeze] record cpu="); SerialLogger::LogDec((int)main_cpu);
    SerialLogger::Log(" disk="); SerialLogger::LogDec(disk ? 1 : 0);
    SerialLogger::Log(" reason="); SerialLogger::Log(ctx.reason); SerialLogger::Log("\r\n");
    if (g_freezetest_mode > 0) {
        SerialLogger::Log("[freezetest] mode="); SerialLogger::LogDec((int)g_freezetest_mode);
        SerialLogger::Log(" PASS cpu="); SerialLogger::LogDec((int)main_cpu);
        SerialLogger::Log(" rip="); SerialLogger::LogHex64(main_rip);
        SerialLogger::Log(" disk="); SerialLogger::LogDec(disk ? 1 : 0);
        SerialLogger::Log("\r\n");
    }
    if (raw) SerialLogger::SetPanicRaw(false);
    __atomic_store_n(&g_recording, 0u, __ATOMIC_RELEASE);
    return disk;
}

bool all_stale_ms(uint32_t ms) {
    uint64_t now = rdtsc();
    uint64_t need = (uint64_t)ms * tsc_per_ms();
    uint32_t ncpu = online_cpus();
    for (uint32_t c = 0; c < ncpu; c++) {
        if (!is_online(c)) continue;
        uint64_t lt = g_cpu[c].last_tick_tsc;
        if (!lt) return false;
        if (now - lt < need) return false;
    }
    return true;
}

void all_stuck_nmi(InterruptFrame* f, uint32_t cpu) {
    bool ex = false;
    if (!__atomic_compare_exchange_n(&g_allstuck_busy, &ex, true, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    if (!g_armed || !all_stale_ms(ALL_STUCK_MS)) {
        __atomic_store_n(&g_allstuck_busy, false, __ATOMIC_RELEASE);
        return;
    }
    uint32_t ncpu = online_cpus();
    uint64_t snap[SMP_MAX_CPUS];
    for (uint32_t c = 0; c < ncpu; c++) snap[c] = g_cpu[c].ticks;
    uint64_t t0 = rdtsc();
    uint64_t grace = (uint64_t)ALL_GRACE_MS * tsc_per_ms();
    bool changed = false;
    while (rdtsc() - t0 < grace) {
        for (uint32_t c = 0; c < ncpu; c++) {
            if (c == cpu || !is_online(c)) continue;
            if (__atomic_load_n(&g_cpu[c].ticks, __ATOMIC_RELAXED) != snap[c]) { changed = true; break; }
        }
        if (changed) break;
        __asm__ __volatile__("pause");
    }
    if (changed) {
        __atomic_store_n(&g_allstuck_busy, false, __ATOMIC_RELEASE);
        return;
    }
    HotSwap::Fail(HOT_C_ALARM, "it hung: every processor stood still for 6 s with interrupts off");   // the kernel before it comes back
    capture_self(cpu, f);
    char rb[160];
    KPanicLog::Buf b{rb, 0, sizeof(rb)};
    b.s("all cpus stuck for "); b.u(ALL_STUCK_MS / 1000u); b.s(" s: timer ticks stopped on every cpu (interrupts off or hard hang)");
    RecCtx ctx = {};
    ctx.reason = rb;
    ctx.main_cpu = cpu;
    ctx.from_nmi = true;
    ctx.self_frame = f;
    record_freeze(ctx);
    g_allstuck_reported = true;
    if (g_restart) {
        uint64_t r0 = rdtsc();
        uint64_t rw = (uint64_t)RESTART_WAIT_MS * tsc_per_ms();
        bool woke = false;
        while (rdtsc() - r0 < rw) {
            for (uint32_t c = 0; c < ncpu; c++) {
                if (!is_online(c)) continue;
                if (__atomic_load_n(&g_cpu[c].ticks, __ATOMIC_RELAXED) != snap[c]) { woke = true; break; }
            }
            if (woke) break;
            __asm__ __volatile__("pause");
        }
        if (!woke) {
            SerialLogger::Log("[freeze] still stuck, restarting (kurono.freeze.restart=1)\r\n");
            HAL::Reboot();
        }
    }
    __atomic_store_n(&g_allstuck_busy, false, __ATOMIC_RELEASE);
}

bool token_present(const char* cl, const char* key) {
    if (!cl || !key) return false;
    int kl = 0; while (key[kl]) kl++;
    for (const char* p = cl; *p;) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        int i = 0; while (i < kl && p[i] == key[i]) i++;
        if (i == kl && (p[i] == 0 || p[i] == ' ' || p[i] == '\t')) return true;
        while (*p && *p != ' ' && *p != '\t') p++;
    }
    return false;
}
int token_value(const char* cl, const char* key, int def) {
    if (!cl || !key) return def;
    int kl = 0; while (key[kl]) kl++;
    for (const char* p = cl; *p;) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        int i = 0; while (i < kl && p[i] == key[i]) i++;
        if (i == kl) {
            int v = 0, any = 0;
            while (p[i] >= '0' && p[i] <= '9') { v = v * 10 + (p[i] - '0'); i++; any = 1; }
            return any ? v : def;
        }
        while (*p && *p != ' ' && *p != '\t') p++;
    }
    return def;
}

void busy_user_entry() {
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/freezebusy", "freezebusy");
    if (p) {
        const char* av[] = { "freezebusy", "185", nullptr };
        const char* envp[] = { "PATH=/usr/bin", "HOME=/home/user", nullptr };
        Userspace::RunProcessWithArgs(p, av, envp);
    }
    for (;;) Scheduler::SleepMs(600000);
}
void busy_io_entry() {
    const char n83[11] = { 'F','R','E','Z','6',' ',' ',' ','B','I','N' };
    const uint32_t gen = DiskLog::VolumeGen();
    uint64_t lba = 0, span = 0; uint32_t sz = 0;
    int rc = DiskLog::RootFileExtent(n83, &lba, &span, &sz);
    if (rc == 2) {
        void* z = PMM::AllocBytes(4096);
        if (z) {
            uint8_t* q = (uint8_t*)z;
            for (int i = 0; i < 4096; i++) q[i] = 0;
            int wr = DiskLog::WriteRootFile(n83, z, 4096);
            PMM::FreeBytes(z, 4096);
            if (wr == 0 || wr == 7) rc = DiskLog::RootFileExtent(n83, &lba, &span, &sz);
        }
    }
    bool ok = (rc == 0 && span >= 4096);
    SerialLogger::Log(ok ? "[freezetest] mode=6 disk writer ready\r\n" : "[freezetest] mode=6 disk writer unavailable\r\n");
    alignas(4096) static uint8_t buf[4096];
    uint64_t end = Timer::GetRealMs64() + 180000;
    uint32_t n = 0;
    while (Timer::GetRealMs64() < end) {
        if (ok) {
            uint32_t* w = (uint32_t*)buf;
            for (int i = 0; i < 1024; i++) w[i] = (n + (uint32_t)i) * 2654435761u;
            DiskLog::WriteRootExtent(lba, buf, 4096, gen);
            n++;
        }
        Scheduler::SleepMs(20);
    }
    SerialLogger::Log("[freezetest] mode=6 disk writes="); SerialLogger::LogDec((int)n); SerialLogger::Log("\r\n");
    for (;;) Scheduler::SleepMs(600000);
}

void test_entry() {
    int mode = g_freezetest_mode;
    SerialLogger::Log("[freezetest] mode="); SerialLogger::LogDec(mode);
    SerialLogger::Log(" waiting for the desktop\r\n");
    while (!Armed()) Scheduler::SleepMs(50);
    Scheduler::SleepMs(2000);
    if (mode == 1) {
        SerialLogger::Log("[freezetest] mode=1 one cpu spins with interrupts off\r\n");
        FreezeTest::SpinCliLoop();
    } else if (mode == 2) {
        LinuxSyscall::SetTestNoKlsSteal(true);
        SerialLogger::Log("[freezetest] mode=2 holding kls for 30 s\r\n");
        LinuxSyscall::LayerLock();
        FreezeTest::HoldKlsSpin(Timer::GetRealMs64() + 30000);
        LinuxSyscall::LayerUnlock();
        SerialLogger::Log("[freezetest] mode=2 released kls\r\n");
        for (;;) Scheduler::SleepMs(600000);
    } else if (mode == 3) {
        SerialLogger::Log("[freezetest] mode=3 desktop sleep armed\r\n");
        for (;;) Scheduler::SleepMs(1000);
    } else if (mode == 4) {
        SerialLogger::Log("[freezetest] mode=4 all cpus spin, pmu=");
        SerialLogger::Log(g_pmu_enabled ? "1" : "0"); SerialLogger::Log("\r\n");
        if (g_hpet_n >= 0) SerialLogger::Log("[freezetest] mode=4 the hpet alarm has to find it alone\r\n");
        else if (!g_pmu_enabled) {
            // qemu has no pmu counters here: route the PIT edge through the ioapic
            // as an NMI (delivery mode 4) to the bsp; the PIT keeps pulsing while
            // every cpu spins with IF off.
            g_nmi_timer_mode = true;   // before the first edge: it must never reach BugCheck
            bool ok = false;
            uint32_t gsi = 0, flags = 0;
            PerCpu* bsp = SMP::ByIndex(0);
            if (KldIoApic::Ensure() && KldIoApic::Resolve(0, true, &gsi, &flags) && bsp) {
                uint32_t svr = SMP::LapicRead(0xF0);
                SMP::LapicWrite(0xF0, svr & ~(1u << 12));   // let lapic EOI broadcast to the ioapic
                ok = KldIoApic::ProgramNmi(gsi, bsp->apic_id, flags, false);
                if (ok) {
                    // one-shot mode: each NMI handler re-arms it, so the NMI line re-edges
                    HAL::OutByte(0x43, 0x30);
                    HAL::OutByte(0x40, 0xFF);
                    HAL::OutByte(0x40, 0xFF);
                }
            }
            SerialLogger::Log(ok ? "[freezetest] mode=4 pit->ioapic NMI armed (qemu fallback)\r\n"
                                 : "[freezetest] mode=4 pit->ioapic NMI arming FAILED\r\n");
        }
        g_freeze_test_allspin = true;
        uint32_t ncpu = online_cpus();
        uint32_t me = SMP::CpuIndex();
        for (uint32_t c = 0; c < ncpu; c++)
            if (c != me && is_online(c)) SMP::KickCpu(c);
        for (volatile int d = 0; d < 200000; d++) __asm__ __volatile__("pause");
        FreezeTest::AllCpuSpinLoop();
    } else if (mode == 5) {
        LinuxSyscall::SetTestNoKlsSteal(true);
        SerialLogger::Log("[freezetest] mode=5 hanging inside the nvme driver holding kls\r\n");
        LinuxSyscall::LayerLock();
        NVMe::FreezeTestHang();
    } else if (mode == 6) {
        SerialLogger::Log("[freezetest] mode=6 heavy load 180 s: 12 busy programs + disk writes\r\n");
        for (int i = 0; i < 12; i++)
            Scheduler::SpawnKernelProcess("freeze6b", busy_user_entry, PRIO_NORMAL, 64, 32 * 1024);
        Scheduler::SpawnKernelProcess("freeze6io", busy_io_entry, PRIO_NORMAL, 64, 32 * 1024);
        uint64_t end = Timer::GetRealMs64() + 181000;
        while (Timer::GetRealMs64() < end) Scheduler::SleepMs(1000);
        uint32_t recs = __atomic_load_n(&g_record_count, __ATOMIC_RELAXED);
        SerialLogger::Log("[freezetest] mode=6 ");
        SerialLogger::Log(recs == 0 ? "PASS" : "FAIL");
        SerialLogger::Log(" records="); SerialLogger::LogDec((int)recs);
        SerialLogger::Log(" busy=12 seconds=180\r\n");
        for (;;) Scheduler::SleepMs(600000);
    }
    for (;;) Scheduler::SleepMs(600000);
}

}  // namespace

void ParseBoot(const char* cmdline) {
    if (!cmdline) return;
    if (token_present(cmdline, "kurono.freezerec=0")) g_enabled = false;
    if (token_present(cmdline, "kurono.freeze.restart=1")) g_restart = true;
    if (token_present(cmdline, "kurono.freeze.hpet=0")) g_hpet_want = false;
    if (token_present(cmdline, "kurono.freeze.pmu=1")) g_pmu_want = true;
    int t = token_value(cmdline, "kurono.freezetest=", 0);
    if (t >= 1 && t <= 6) {
        g_freezetest_mode = t;
        __atomic_store_n(&g_freezetest_mode, t, __ATOMIC_RELEASE);
    }
}

void InitCpu() {
    if (!g_enabled) return;
    {   // let a local EOI broadcast to the ioapic (SVR bit 12 clear)
        uint32_t svr = SMP::LapicRead(0xF0);
        if (svr & (1u << 12)) SMP::LapicWrite(0xF0, svr & ~(1u << 12));
    }
    bool ok = false;
    if (g_pmu_want && CPUDetect::GetInfo().vendor == CPU_VENDOR_INTEL) {
        uint32_t a = 0, b = 0, c = 0, d = 0;
        cpuid_count(0xA, 0, &a, &b, &c, &d);
        // the global registers below came with version 2; edx: how many fixed counters, how wide
        const uint32_t width = (d >> 5) & 0xFFu;
        if ((a & 0xFFu) >= 2u && (d & 0x1Fu) && width >= 32u && width < 64u) {
            g_fixed_mask = (1ull << width) - 1;
            ok = true;
        }
    }
    __atomic_store_n(&g_pmu_enabled, ok, __ATOMIC_RELEASE);
    if (!ok) return;
    SMP::LapicWrite(0x340, (4u << 8));          // LVT PMI: delivery mode NMI
    wrmsr(0x390, PMU_STAT_BIT);                 // clear fixed counter 0 overflow status
    wrmsr(0x38D, 0x0Bu);                        // IA32_FIXED_CTR_CTRL: ring 0 + ring 3 + interrupt on overflow
    wrmsr(0x38F, PMU_STAT_BIT);                 // IA32_PERF_GLOBAL_CTRL: fixed counter 0 on
    rearm_pmu();
}

void Init() {
    if (!g_enabled) {
        SerialLogger::Log("[freeze] recorder off (kurono.freezerec=0)\r\n");
        return;
    }
    InitCpu();
    SerialLogger::Log("[freeze] recorder on: pmu NMI ");
    if (__atomic_load_n(&g_pmu_enabled, __ATOMIC_ACQUIRE))
        SerialLogger::Log("fixed counter 0 (Intel, cpuid.0xA present, 2000 ms)\r\n");
    else
        SerialLogger::Log(g_pmu_want ? "unavailable (cpuid.0xA has no Intel fixed counter; all-cpus-stuck needs it)\r\n"
                                     : "off (kurono.freeze.pmu=1 turns it on, not proven on real hardware)\r\n");
    if (g_restart) SerialLogger::Log("[freeze] restart after a total freeze is on\r\n");
    if (g_freezetest_mode > 0) {
        SerialLogger::Log("[freeze] freezetest mode="); SerialLogger::LogDec((int)g_freezetest_mode); SerialLogger::Log("\r\n");
    }
}

void Arm() {
    if (g_armed || !g_enabled) return;
    g_armed = true;
    g_arm_ms = Timer::GetRealMs64();
    g_poll_init = false;
    hpet_start();
}

bool Armed() { return g_armed; }
bool Enabled() { return g_enabled; }
bool TestAllSpinWanted() { return g_freeze_test_allspin; }

extern "C" void screen_cpu_tick(uint32_t cpu);   // kurono_kernel.cpp
void OnTimer(uint32_t cpu, uint64_t rip, uint64_t cs, uint64_t rsp) {
    screen_cpu_tick(cpu);
    if (!g_enabled || cpu >= SMP_MAX_CPUS) return;
    CpuRec* r = &g_cpu[cpu];
    __atomic_add_fetch(&r->ticks, 1ull, __ATOMIC_RELAXED);
    __atomic_store_n(&r->last_tick_tsc, rdtsc(), __ATOMIC_RELAXED);
    r->last_timer_rip = rip;
    r->last_timer_rsp = rsp;
    r->last_timer_cs = cs;
    hpet_pet();
}

void NoteTimerIrq(uint32_t cpu, bool in) {
    if (cpu < SMP_MAX_CPUS) g_cpu[cpu].in_timer = in ? 1 : 0;
}

void NoteIrq(uint32_t cpu, uint32_t vec, uint64_t rip) {
    if (!g_enabled || cpu >= SMP_MAX_CPUS) return;
    g_cpu[cpu].last_vec = vec;
    g_cpu[cpu].last_irq_rip = rip;
}

bool OnNmi(InterruptFrame* f) {
    if (!g_enabled || !f) return false;
    uint32_t cpu = SMP::CpuIndex();
    if (cpu >= SMP_MAX_CPUS) return false;
    bool handled = false;
    if (g_hpet_n >= 0 && cpu == 0 && g_armed && !g_allstuck_busy && !g_allstuck_reported && all_stale_ms(ALL_STUCK_MS)) {
        all_stuck_nmi(f, cpu);
        return true;
    }
    uint32_t ex = __atomic_load_n(&g_nmi_expect[cpu], __ATOMIC_ACQUIRE);
    if (ex) {
        capture_probe(cpu, f, ex);
        __atomic_store_n(&g_nmi_expect[cpu], 0, __ATOMIC_RELEASE);
        handled = true;
    }
    if (__atomic_load_n(&g_pmu_enabled, __ATOMIC_ACQUIRE)) {
        uint64_t st = rdmsr(0x38E);
        if (st & PMU_STAT_BIT) {
            wrmsr(0x390, PMU_STAT_BIT);
            rearm_pmu();
            SMP::LapicWrite(0xB0, 0);
            // re-arm the pit one-shot (~18 Hz) for the next NMI
            HAL::OutByte(0x43, 0x30);
            HAL::OutByte(0x40, 0xFF);
            HAL::OutByte(0x40, 0xFF);
            handled = true;
            if (!g_allstuck_reported && !g_allstuck_busy && g_armed)
                all_stuck_nmi(f, cpu);
        }
    } else if (__atomic_load_n(&g_nmi_timer_mode, __ATOMIC_ACQUIRE)) {
        if (!handled) {
            SMP::LapicWrite(0xB0, 0);
            // re-arm the pit one-shot (~18 Hz) for the next NMI
            HAL::OutByte(0x43, 0x30);
            HAL::OutByte(0x40, 0xFF);
            HAL::OutByte(0x40, 0xFF);
            handled = true;
            if (!g_allstuck_reported && !g_allstuck_busy && g_armed)
                all_stuck_nmi(f, cpu);
        }
    }
    // the alarm after a pause of the whole machine (a debugger, a suspended vm): the ticks are back, so go on
    if (!handled && g_hpet_n >= 0 && cpu == 0) { hpet_push(); handled = true; }
    return handled;
}

bool OnTestIpi() {
    if (!g_freeze_test_allspin) return false;
    FreezeTest::AllCpuSpinLoop();
    return true;
}

void OnGuiHook() {
    if (g_freezetest_mode != 3 || !g_armed || g_test_desktop_started) return;
    if (Timer::GetRealMs64() - g_arm_ms < 2000) return;
    g_test_desktop_started = true;
    g_test_desktop_rip = (uint64_t)(uintptr_t)&FreezeTest::DesktopSleepForever;
    SerialLogger::Log("[freezetest] mode=3 desktop task sleeps forever\r\n");
    FreezeTest::DesktopSleepForever();
}

void Poll() {
    if (!g_enabled || !g_armed) return;
    uint32_t e = 0;
    if (!__atomic_compare_exchange_n(&g_poll_busy, &e, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    uint32_t ncpu = online_cpus();
    uint64_t now = Timer::GetRealMs64();
    // a transfer waits for a slow usb stick: whoever hangs on it goes on afterwards
    if (!g_poll_init || now < g_last_poll_ms || now - g_last_poll_ms > POLL_GAP_RESET_MS || USB::WaitingForStick()) {
        for (uint32_t c = 0; c < ncpu; c++) {
            g_seen_ticks[c] = __atomic_load_n(&g_cpu[c].ticks, __ATOMIC_RELAXED);
            g_unchanged_since[c] = now;
        }
        g_poll_init = true;
        g_last_poll_ms = now;
        __atomic_store_n(&g_poll_busy, 0u, __ATOMIC_RELEASE);
        return;
    }
    g_last_poll_ms = now;

    for (uint32_t c = 0; c < ncpu; c++) {
        if (!is_online(c)) continue;
        uint64_t tk = __atomic_load_n(&g_cpu[c].ticks, __ATOMIC_RELAXED);
        if (tk != g_seen_ticks[c]) {
            g_seen_ticks[c] = tk;
            g_unchanged_since[c] = now;
            g_tick_reported_mask &= ~(1u << (c & 31u));
        } else if (!g_unchanged_since[c]) {
            g_unchanged_since[c] = now;
        }
    }
    if (g_have_record && now >= g_last_record_ms && now - g_last_record_ms < 30000) {
        __atomic_store_n(&g_poll_busy, 0u, __ATOMIC_RELEASE);
        return;
    }

    // (a) a cpu whose timer tick stopped counting (another cpu sees it)
    for (uint32_t c = 0; c < ncpu; c++) {
        if (!is_online(c)) continue;
        if (g_unchanged_since[c] && now - g_unchanged_since[c] >= HARD_HANG_MS &&
            !(g_tick_reported_mask & (1u << (c & 31u)))) {
            g_tick_reported_mask |= (1u << (c & 31u));
            uint64_t dur = now - g_unchanged_since[c];
            char rb[192];
            KPanicLog::Buf b{rb, 0, sizeof(rb)};
            b.s("cpu "); b.u(c); b.s(" timer tick stopped for "); b.u(dur);
            b.s(" ms (hard hang, interrupts off)");
            RecCtx ctx = {};
            ctx.reason = rb; ctx.main_cpu = c;
            record_freeze(ctx);
            __atomic_store_n(&g_poll_busy, 0u, __ATOMIC_RELEASE);
            return;
        }
    }

    // (b1) kls held past the limit
    uint32_t owner = LinuxSyscall::KlsOwnerCpu();
    if (owner != 0xFFFFFFFFu && owner < ncpu && is_online(owner)) {
        uint64_t hold = LinuxSyscall::KlsHoldMs(owner);
        if (owner != g_kls_reported_owner) { g_kls_reported_owner = owner; g_kls_reported_hold = 0; }
        if (hold < g_kls_reported_hold) g_kls_reported_hold = 0;
        if (hold >= KERNEL_HOLD_MS && g_kls_reported_hold == 0) {
            g_kls_reported_hold = hold;
            char rb[192];
            KPanicLog::Buf b{rb, 0, sizeof(rb)};
            b.s("kls held by cpu "); b.u(owner); b.s(" for "); b.u(hold);
            b.s(" ms (cpu has not left the kernel)");
            RecCtx ctx = {};
            ctx.reason = rb; ctx.main_cpu = owner;
            record_freeze(ctx);
            __atomic_store_n(&g_poll_busy, 0u, __ATOMIC_RELEASE);
            return;
        }
    } else {
        g_kls_reported_owner = 0xFFFFFFFFu; g_kls_reported_hold = 0;
    }

    // (b2) the desktop loop stopped advancing
    uint32_t lfm = KernelProcesses::LastGuiFrameMs();
    uint32_t now32 = (uint32_t)Timer::GetRealMs64();
    if (lfm != 0 && !KSA::SecureDesktopActive() && !ProcessFreeze::Frozen()) {
        int32_t age = (int32_t)(now32 - lfm);
        if (age > (int32_t)DESKTOP_FRAME_MS && g_desktop_reported_frame != lfm) {
            // if kls has been held nearly as long, it is the cause and its holder's
            // rip/stack is the one to keep (the desktop went stale just after it).
            uint32_t ko = LinuxSyscall::KlsOwnerCpu();
            if (ko != 0xFFFFFFFFu && ko < ncpu && is_online(ko)) {
                uint64_t kh = LinuxSyscall::KlsHoldMs(ko);
                if (kh >= KERNEL_HOLD_MS - 1000) {
                    g_desktop_reported_frame = lfm;
                    char rb[192];
                    KPanicLog::Buf b{rb, 0, sizeof(rb)};
                    b.s("kls held by cpu "); b.u(ko); b.s(" for "); b.u(kh);
                    b.s(" ms (cpu has not left the kernel)");
                    RecCtx ctx = {};
                    ctx.reason = rb; ctx.main_cpu = ko;
                    record_freeze(ctx);
                    __atomic_store_n(&g_poll_busy, 0u, __ATOMIC_RELEASE);
                    return;
                }
            }
            g_desktop_reported_frame = lfm;
            uint32_t gpid = 0, gcpu = 0;
            uint64_t srsp = 0, low = 0, high = 0;
            bool gui = Scheduler::KernelProcDebug("gui", &gpid, &gcpu, &srsp, &low, &high);
            RecCtx ctx = {};
            uint64_t stk[24]; uint32_t sn = 0;
            if (gui && srsp) {
                uint64_t cr3 = SMP::KernelCr3();
                if (!cr3) cr3 = read_cr3();
                sn = scan_stack(cr3, srsp, stk, 24);
            }
            ctx.main_cpu = gui ? gcpu : 0;
            ctx.task_override = "gui";
            ctx.pid_override = gpid;
            if (g_freezetest_mode == 3 && g_test_desktop_rip) {
                ctx.has_rip_override = true; ctx.rip_override = g_test_desktop_rip;
            } else if (sn) {
                ctx.has_rip_override = true; ctx.rip_override = stk[0];
            }
            if (sn) {
                ctx.has_stack_override = true; ctx.stack_override_n = sn;
                for (uint32_t i = 0; i < sn; i++) ctx.stack_override[i] = stk[i];
            }
            char rb[192];
            KPanicLog::Buf b{rb, 0, sizeof(rb)};
            b.s("desktop task gui drew no frame for "); b.u((uint32_t)age);
            b.s(" ms (cpu "); b.u(ctx.main_cpu); b.s(")");
            ctx.reason = rb;
            record_freeze(ctx);
            __atomic_store_n(&g_poll_busy, 0u, __ATOMIC_RELEASE);
            return;
        }
    }

    __atomic_store_n(&g_poll_busy, 0u, __ATOMIC_RELEASE);
}

void SpawnTest() {
    if (g_freezetest_mode <= 0) return;
    SerialLogger::Log("[freezetest] spawning mode ");
    SerialLogger::LogDec((int)g_freezetest_mode);
    SerialLogger::Log(" runner\r\n");
    Scheduler::SpawnKernelProcess("freezetest", test_entry, PRIO_NORMAL, 64, 32 * 1024);
}

}  // namespace FreezeRec

// end of file.
