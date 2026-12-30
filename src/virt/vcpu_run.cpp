#include "vm_trace.h"
#include "hypervisor.h"
#include "vlapic.h"
#include "vm_host.h"
#include "vblk.h"
#include "ept.h"
#include "guest_mem.h"
#include "../proc/smp.h"
#include "../proc/scheduler.h"
#include "../proc/stallrec.h"
#include "../linux/linux_syscall.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../kernel/elf_loader.h"
#include "../kernel/userspace.h"
#include "../kernel/pmm.h"

extern "C" uint8_t g_vmx_guest_fx[512];
void LinuxSyscallVcpuWake(uint32_t k);

VmTrace::Counts VmTrace::cpu[HV_MAX_VCPU] = {};
uint32_t VmTrace::ports[65536] = {};
volatile int VmTrace::lock_cpu = -1;

namespace {
struct Th {
    volatile uint32_t busy;       // a thread is inside VcpuRun for this vcpu
    volatile uint32_t in_guest;   // host cpu + 1 while the guest runs
    volatile uint32_t left;       // counts guest exits: "it was out since"
    volatile uint8_t  sipi, initreq, started, halted, halt_off, pvkick;
    uint8_t  vec, short_mem;
    bool     set_up;              // its vmcs has been built
    uint64_t steal_gpa, steal_ns, out_ns;
    uint64_t pv_eoi_gpa;           // kvm pv eoi byte, guest physical address
    bool     pv_eoi_pending;       // the byte was set to 1 before this entry
    uint64_t pv_eoi;               // how many ends of interrupt came that way
    bool     out_ready;           // it left because its time was up, not because it halted
    uint64_t exits, runs, parks, yields, polls;
    volatile uint64_t wake_at;    // a wake was sent and the thread has not come back yet
    uint64_t wakes, wake_ns, wake_max;
    uint32_t kicks, pv_wakes, backwards, tlb_flushes;
    uint32_t flags, reason;
    volatile uint8_t parking;
    uint64_t rsp;
    uint64_t rip; uint32_t port;   // where it last left the guest, for the debug line
};
Th g_th[HV_MAX_VCPU];
volatile uint32_t g_gen = 1;                    // bumped when ept leaves are removed
uint32_t g_cpu_gen[SMP_MAX_CPUS];               // the generation each host cpu flushed for
uint32_t g_rate = 0;                            // preemption timer = tsc >> rate
bool     g_have_timer = false;
bool     g_trace = false;
uint64_t g_reason[70];
uint32_t g_slice_us = 5000, g_poll_us = 30;
bool g_poll_fixed;                               // kurono.vm.haltpoll was given
DetachedHandle g_h;
bool     g_spawned = false;
uint64_t g_owner_as = 0;

inline uint64_t tsc() { uint32_t lo, hi; asm volatile("rdtsc" : "=a"(lo), "=d"(hi)); return ((uint64_t)hi << 32) | lo; }

struct __attribute__((packed)) StealRec { uint64_t steal; uint32_t version, flags; volatile uint8_t preempted; uint8_t pad[47]; };
StealRec* steal_rec(const Th& t) {
    if (!(t.steal_gpa & 1)) return nullptr;
    const uint64_t g = t.steal_gpa & ~0x3Full;
    return GuestMemoryManager::ContigBytes(g) >= sizeof(StealRec) ? (StealRec*)GuestMemoryManager::GuestPhysToHost(g) : nullptr;
}
}

VmTrace::State VmTrace::Read(int k, bool threaded) {
    if (!threaded) {
        const Counts& c = cpu[k];
        return {c.rip, c.exits, c.ready_ns, 0, c.flags, c.reason, (uint32_t)c.kicks, 0, 0,
                c.exits != 0, c.parked, c.parked, !c.parked, false};
    }
    const Th& t = g_th[k];
    return {t.rip, t.exits, __atomic_load_n(&t.wake_at, __ATOMIC_RELAXED), t.runs, t.flags, t.reason,
            __atomic_load_n(&t.kicks, __ATOMIC_RELAXED), __atomic_load_n(&t.pv_wakes, __ATOMIC_RELAXED),
            t.in_guest, !!t.started, !!t.halted, !!t.parking, !!t.busy, !!t.pvkick};
}

bool Hypervisor::g_threads = false;
uint32_t Hypervisor::PV_FEATURES = 0;
bool Hypervisor::PvOn() { return g_threads; }

// what this cpu says about itself: with all of it hidden the guest assumes every known bug and runs
// with separated page tables, retpolines and buffer clears that this cpu does not need. only the
// "not affected" bits are passed on.
uint64_t Hypervisor::ArchCaps() {
    if (!g_threads) return 0;
    uint32_t a, b, c, d;
    asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(7), "c"(0));
    if (!(d & (1u << 29))) return 0;
    return VMM::ReadMSR(0x10A) & ((1u << 0) | (1u << 3) | (1u << 4) | (1u << 5) | (1u << 6) | (1u << 8) | (1u << 13) |
                                  (1u << 14) | (1u << 15) | (1u << 20) | (1u << 24) | (1u << 26) | (1u << 27));
}

bool Hypervisor::VcpuMsrWrite(vCPU* c, uint32_t msr, uint64_t v) {
    if (!g_threads) return false;
    const int k = CurrentVcpu();
    if (msr == 0x4B564D03) {                                     // steal time record
        g_th[k].steal_gpa = v;
        StealRec* r = steal_rec(g_th[k]);
        if (r) for (unsigned i = 0; i < sizeof(StealRec); i++) ((volatile uint8_t*)r)[i] = 0;
        return false;                                            // remembered too, a read returns it
    }
    if (msr == 0x4B564D04) {                                     // kvm pv eoi: a byte in guest memory instead of an msr exit
        Th& t = g_th[k];
        if (t.pv_eoi_gpa) Hypervisor::PvEoiExchange(t.pv_eoi_gpa, 0, nullptr);
        t.pv_eoi_pending = false;
        t.pv_eoi_gpa = (v & 1) ? (v & ~1ull) : 0;      // bit 0 enables; the rest is the aligned address
        if (t.pv_eoi_gpa) Hypervisor::PvEoiExchange(t.pv_eoi_gpa, 0, nullptr);
        return false;
    }
    (void)c;
    return false;
}

bool Hypervisor::VcpuHasWork(int k) {
    Th& t = g_th[k];
    if (!g_threads) return true;                                 // over: the call returns that
    if (vm_state != VM_STATE_RUNNING) return false;              // not yet, paused, or stopping: sleep until kicked
    if (t.initreq) return true;
    if (!t.started) return t.sipi != 0;                          // linux sends two, the second one stays behind
    if (!t.halted || t.pvkick) return true;
    if (t.halt_off) return false;                                // halted with interrupts off: only a kick ends that
    if (VLapic::Pending(k) >= 0 || (k == 0 && PicPending())) return true;
    const uint64_t due = VLapic::DueNs(k);
    return due && due <= VMExitHandler::GuestClockNs();
}

// an interrupt (or a start, a stop) for vcpu k was just posted: make it look.
void Hypervisor::VcpuKick(int k) {
    if (k < 0 || k >= nvcpus) return;
    Th& t = g_th[k];
    __atomic_fetch_add(&t.kicks, 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);                     // pairs with the entry: in_guest, then the last look
    const uint32_t g = __atomic_load_n(&t.in_guest, __ATOMIC_SEQ_CST);
    if (g) { if (g - 1 != SMP::CpuIndex()) SMP::KickCpu(g - 1); return; }
    if (!__atomic_load_n(&t.busy, __ATOMIC_SEQ_CST)) {
        uint64_t empty = 0;
        __atomic_compare_exchange_n(&t.wake_at, &empty, VMExitHandler::GuestClockNs(), false,
                                    __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        LinuxSyscallVcpuWake((uint32_t)k);
    }
}

// init / startup ipis (from the lapic emulation, on the sender's thread)
void Hypervisor::VcpuIpi(int k, int mode, uint8_t vector) {
    if (k <= 0 || k >= nvcpus) return;
    Th& t = g_th[k];
    if (mode == 5) { if (t.started) __atomic_store_n(&t.initreq, (uint8_t)1, __ATOMIC_SEQ_CST); }
    else if (mode == 6) {
        if (t.started && !t.initreq) return;                     // only a cpu that waits for one takes it
        t.vec = vector;
        __atomic_store_n(&t.sipi, (uint8_t)1, __ATOMIC_SEQ_CST);
    } else return;
    VcpuKick(k);
}

// every vcpu that is inside the guest right now leaves it, and no cpu enters again before it dropped
// its cached ept translations. the caller already removed the leaves.
void Hypervisor::VcpuFlushEpt() {
    __atomic_add_fetch(&g_gen, 1u, __ATOMIC_SEQ_CST);
    const uint32_t me = SMP::CpuIndex();
    uint32_t seen[HV_MAX_VCPU];
    for (int k = 0; k < nvcpus; k++) seen[k] = __atomic_load_n(&g_th[k].left, __ATOMIC_SEQ_CST);
    const uint64_t t0 = Timer::GetRealMs64();
    for (int k = 0; k < nvcpus; k++) {
        for (int i = 0; ; i++) {
            const uint32_t g = __atomic_load_n(&g_th[k].in_guest, __ATOMIC_SEQ_CST);
            if (!g || g - 1 == me || __atomic_load_n(&g_th[k].left, __ATOMIC_SEQ_CST) != seen[k]) break;
            if ((i & 1023) == 0) SMP::KickCpu(g - 1);
            if (Timer::GetRealMs64() - t0 > 2000) { SerialLogger::Log("[vcpu] a guest cpu did not leave for an ept flush\r\n"); break; }
            asm volatile("pause");
        }
    }
}

void Hypervisor::VcpuControls(vCPU* c, int k) {                  // its vmcs is current here
    VMM::VMWrite(VMCS_EPT_POINTER, EPTManager::BuildEPTP(ept_root));
    WriteBitmaps();
    const uint64_t basic = VMM::ReadMSR(0x480);
    const uint64_t pin = VMM::ReadMSR(((basic >> 55) & 1) ? 0x48D : 0x481);
    g_rate = (uint32_t)(VMM::ReadMSR(0x485) & 0x1F);
    g_have_timer = ((pin >> 32) & PIN_PREEMPT_TIMER) != 0;
    if (g_have_timer) {
        VMM::VMWrite(VMCS_PIN_BASED_CONTROLS, VMM::VMRead(VMCS_PIN_BASED_CONTROLS) | PIN_PREEMPT_TIMER);
        c->timer_ticks = 0xFFFFFFFFu;
        VMM::VMWrite(0x482E, c->timer_ticks);
    }
    c->vpid = 0;
    if (VMM::HasVpid() && !HasFlag("kurono.vm.vpid=0")) {
        c->vpid = (uint16_t)(k + 1);
        VMM::VMWrite(VMCS_VPID, c->vpid);
        VMM::VMWrite(VMCS_PROC_BASED_CONTROLS2, VMM::VMRead(VMCS_PROC_BASED_CONTROLS2) | PROC2_ENABLE_VPID);
    }
    c->win_on = false;
}

// the vm host thread made vcpu 0 and took its first exit; from here a thread owns it
void Hypervisor::VcpuHandOver() {
    vCPU* c = vcpus[0];
    if (!g_threads || !c || c->type != VIRT_INTEL_VTX) return;
    VMM::VMPtrLoad(c->vmcs);
    VcpuControls(c, 0);
    c->inj_valid = (VMM::VMRead(VMCS_ENTRY_INT_INFO) >> 31) & 1;
    VMM::VMClear(c->vmcs);
    c->launched = false;
    VMM::SetCurrent(nullptr);
    g_th[0].set_up = true;
    vhalted[0] = false;
    __atomic_store_n(&g_th[0].started, (uint8_t)1, __ATOMIC_SEQ_CST);
    VcpuKick(0);
}

bool Hypervisor::VcpuStartAt(vCPU* c, int k, uint8_t vec) {      // real mode at the startup ipi's page
    if (!VMM::SetupVCPU(c)) return false;
    VcpuControls(c, k);
    uint64_t f0 = 0, f1 = ~0ULL;
    VMM::SafeReadMSR(MSR_IA32_VMX_CR0_FIXED0, f0);
    VMM::VMWrite(VMCS_CR0_GUEST_HOST_MASK, f0 & ~((1ULL << 0) | (1ULL << 31)));
    VMM::SafeReadMSR(MSR_IA32_VMX_CR4_FIXED0, f0);
    VMM::SafeReadMSR(MSR_IA32_VMX_CR4_FIXED1, f1);
    VMM::VMWrite(VMCS_GUEST_CR4, f0 & f1);
    VMM::VMWrite(VMCS_CR4_GUEST_HOST_MASK, f0 | ~f1);
    VMM::VMWrite(VMCS_CR4_READ_SHADOW, 0);
    const uint64_t seg = (uint64_t)vec << 8;
    VMM::VMWrite(VMCS_GUEST_CS_SEL, seg);
    VMM::VMWrite(VMCS_GUEST_CS_BASE, seg << 4);
    VMM::VMWrite(VMCS_GUEST_RIP, 0);
    VMM::VMWrite(VMCS_ENTRY_INT_INFO, 0);
    for (int i = 0; i < 16; i++) c->regs[i] = 0;
    for (int i = 0; i < 6; i++) c->sw_msr[i] = 0;
    for (int i = 0; i < 8; i++) c->dr[i] = 0;
    c->dr[6] = 0xFFFF0FF0ULL; c->dr[7] = 0x400ULL;
    for (int i = 0; i < 512; i++) c->fx[i] = g_vmx_guest_fx[i];
    c->cr2 = 0; c->inj_valid = false; c->launched = false; c->late_valid = false;
    VMM::ResetXs(c);
    c->last_cpu = 0xFFFFFFFFu;
    VMM::VMClear(c->vmcs);
    return true;
}

// put the most urgent pending interrupt into the entry fields. lapic interrupts are this vcpu's own
// business; the 8259 (vcpu 0 only) is shared with the device side and needs the vm lock.
void Hypervisor::VcpuInject(vCPU* c, int k) {
    if (c->late_valid && !c->inj_valid && (VMM::VMRead(VMCS_GUEST_RFLAGS) & (1u << 9)) && !(VMM::VMRead(VMCS_GUEST_INTERRUPTIBILITY) & 3)) {
        if (c->late_event & (1u << 11)) VMM::VMWrite(VMCS_ENTRY_EXCEPTION_ERROR, c->late_err);
        const uint32_t lt = (c->late_event >> 8) & 7;
        if (lt == 4 || lt == 5 || lt == 6) VMM::VMWrite(VMCS_ENTRY_INSTR_LENGTH, c->late_len);
        VMM::VMWrite(VMCS_ENTRY_INT_INFO, c->late_event);
        c->inj_valid = true; c->late_valid = false;
        return;
    }
    const int lv = VLapic::Pending(k);
    if (k == 0 && PicPending()) {
        ParLock(); ParSetCtx(0);
        const uint64_t before = VMM::VMRead(VMCS_ENTRY_INT_INFO) >> 31;
        CheckAndInjectPendingIRQs();
        c->win_on = (VMM::VMRead(VMCS_PROC_BASED_CONTROLS) & PROC_INT_WINDOW_EXIT) != 0;
        if (!before && ((VMM::VMRead(VMCS_ENTRY_INT_INFO) >> 31) & 1)) c->inj_valid = true;
        ParUnlock();
        return;
    }
    if (lv < 0) return;
    if (!c->inj_valid && (VMM::VMRead(VMCS_GUEST_RFLAGS) & (1u << 9)) && !(VMM::VMRead(VMCS_GUEST_INTERRUPTIBILITY) & 3)) {
        VMM::VMWrite(VMCS_ENTRY_INT_INFO, (uint32_t)lv | (1u << 31));
        VLapic::Accept(k, lv);
        c->inj_valid = true;
        stats.irq_injections++;
        if (VLapic::Pending(k) < 0) return;
    }
    if (!c->win_on) {                                            // tell us when it can take one
        VMM::VMWrite(VMCS_PROC_BASED_CONTROLS, VMM::VMRead(VMCS_PROC_BASED_CONTROLS) | PROC_INT_WINDOW_EXIT);
        c->win_on = true;
    }
}

// the exits that need no lock. true = done
bool Hypervisor::VcpuFastExit(vCPU* c, int k, uint32_t reason, bool* give_up) {
    Th& t = g_th[k];
    switch (reason) {
        case EXIT_REASON_EXTERNAL_INT:
        case EXIT_REASON_PREEMPT_TIMER:
            return true;
        case EXIT_REASON_EXCEPTION_NMI:
            if ((((uint32_t)VMM::VMRead(VMCS_EXIT_INT_INFO) >> 8) & 7) == 2) { asm volatile("int $2"); return true; }   // a host nmi
            return false;
        case EXIT_REASON_INT_WINDOW:
            VMM::VMWrite(VMCS_PROC_BASED_CONTROLS, VMM::VMRead(VMCS_PROC_BASED_CONTROLS) & ~(uint64_t)PROC_INT_WINDOW_EXIT);
            c->win_on = false;
            return true;
        case EXIT_REASON_HLT: {
            VMExitHandler::AdvanceGuestRIP(c);
            VMM::VMWrite(VMCS_GUEST_INTERRUPTIBILITY, 0);        // the sti before it is over
            const uint64_t rf = VMM::VMRead(VMCS_GUEST_RFLAGS);
            VmTrace::cpu[k].halts++;
            t.halt_off = !(rf & (1u << 9));
            if (t.pvkick) { t.pvkick = 0; return true; }
            t.halted = 1;
            return true;
        }
        case EXIT_REASON_PAUSE:
            VMExitHandler::AdvanceGuestRIP(c);
            *give_up = true;
            return true;
        case EXIT_REASON_CPUID:
            VMExitHandler::HandleCPUID(c);
            return true;
        case EXIT_REASON_VMCALL:
            if ((uint32_t)c->regs[0] == 5) {                     // KVM_HC_KICK_CPU: rcx = apic id
                const uint64_t id = c->regs[1];
                if (id < (uint64_t)nvcpus) {
                    __atomic_fetch_add(&g_th[id].pv_wakes, 1u, __ATOMIC_RELAXED);
                    __atomic_store_n(&g_th[id].pvkick, (uint8_t)1, __ATOMIC_SEQ_CST);
                    VcpuKick((int)id);
                }
                c->regs[0] = 0;
                VMExitHandler::AdvanceGuestRIP(c);
                return true;
            }
            if ((uint32_t)c->regs[0] == 10) {                    // KVM_HC_SEND_IPI: a bitmap of 128 apic ids from rdx
                const uint64_t lo = c->regs[3], hi = c->regs[1], base = c->regs[2], icr = c->regs[6];
                uint64_t n = 0;
                for (uint64_t i = 0; i < 128 && base + i < (uint64_t)nvcpus; i++)
                    if (((i < 64 ? lo >> i : hi >> (i - 64)) & 1)) { if (((icr >> 8) & 7) <= 1) VLapic::Raise((int)(base + i), (uint8_t)icr); n++; }
                c->regs[0] = n;
                VMExitHandler::AdvanceGuestRIP(c);
                return true;
            }
            return false;
        case EXIT_REASON_WRMSR: {
            const uint32_t m = (uint32_t)c->regs[1];
            if ((m < 0x800 || m > 0x8FF) && m != 0x6E0) return false;
            if (!VLapic::MsrWrite(k, m, (c->regs[2] << 32) | (uint32_t)c->regs[0])) return false;
            VMExitHandler::AdvanceGuestRIP(c);
            return true;
        }
        case EXIT_REASON_RDMSR: {
            const uint32_t m = (uint32_t)c->regs[1];
            uint64_t v = 0;
            if ((m < 0x800 || m > 0x8FF) && m != 0x6E0) return false;
            if (!VLapic::MsrRead(k, m, &v)) return false;
            c->regs[0] = (uint32_t)v; c->regs[2] = v >> 32;
            VMExitHandler::AdvanceGuestRIP(c);
            return true;
        }
        case EXIT_REASON_EPT_VIOLATION: {                        // first touch of a piece of guest ram
            const uint64_t gpa = VMM::VMRead(VMCS_GUEST_PHYS_ADDR);
            if (!GuestMemoryManager::IsLazy() || !GuestMemoryManager::IsRam(gpa)) return false;
            if (LazyMapRAM(gpa)) { t.short_mem = 0; return true; }
            // look a little longer, and never keep an interrupt waiting: the balloon's own answers come in
            // on a cpu that may sit right here
            for (const uint64_t stop = tsc() + VMExitHandler::NsToTsc(500000); tsc() < stop; ) {
                if (VLapic::Pending(k) >= 0 || (k == 0 && PicPending())) return true;
                if (PMM::GetFreeMemory() > (PMM::GetTotalMemory() / 32) + (16ull << 20) && LazyMapRAM(gpa)) { t.short_mem = 0; return true; }
                asm volatile("pause");
            }
            t.short_mem = 1;                                     // the host has none to give: wait for the balloon
            *give_up = true;
            return true;
        }
        default: return false;
    }
}

// kvm pv eoi: before an entry the byte is set to 1 when no interrupt is waiting and one is in
// service; the guest's eoi clears that bit instead of writing the apic, and the next exit
// completes it here. a byte still 1 means the guest did not eoi.
static void pv_eoi_check(int k) {
    Th& t = g_th[k];
    if (!t.pv_eoi_pending) return;
    t.pv_eoi_pending = false;
    if (!t.pv_eoi_gpa) return;
    uint8_t v = 0;
    if (!Hypervisor::PvEoiExchange(t.pv_eoi_gpa, 0, &v)) return;
    if (!(v & 1)) { VLapic::Write(k, 0xB0, 0); t.pv_eoi++; }
}
static void pv_eoi_arm(int k) {
    Th& t = g_th[k];
    if (!t.pv_eoi_gpa || t.pv_eoi_pending) return;
    if (VLapic::InService(k) < 0 || VLapic::IrrPending(k)) return;
    if (Hypervisor::PvEoiExchange(t.pv_eoi_gpa, 1, nullptr)) t.pv_eoi_pending = true;
}

// one stay of vcpu k in the kernel. 0 = its time is up (yield, then call again), 1 = halted, 2 = over.
//
int Hypervisor::VcpuRun(int k) {
    if (k < 0 || k >= HV_MAX_VCPU) return 2;
    Th& t = g_th[k];
    if (__atomic_exchange_n(&t.busy, 1u, __ATOMIC_SEQ_CST)) return 2;
    struct Out { Th& t; ~Out() { __atomic_store_n(&t.busy, 0u, __ATOMIC_SEQ_CST); } } out{t};
    if (!g_threads || k >= nvcpus) return 2;
    t.parking = 0;
    if (vm_state != VM_STATE_RUNNING) return 1;                  // the host decides when this goes on
    vCPU* c = vcpus[k];
    if (t.initreq) { t.initreq = 0; t.started = 0; t.halted = 0; t.pvkick = 0; VLapic::ResetOne(k); }
    if (!t.started) {
        if (!t.sipi) return 1;
        t.sipi = 0;
        ParLock();
        const bool ok = VcpuStartAt(c, k, t.vec);
        ParUnlock();
        if (!ok) { SerialLogger::Log("[vcpu] setup failed\r\n"); return 1; }
        t.set_up = true; t.halted = 0;
        t.started = 1;
        SerialLogger::Log("[vcpu] guest cpu "); SerialLogger::LogDec(k); SerialLogger::Log(" started on cpu "); SerialLogger::LogDec((int)SMP::CpuIndex()); SerialLogger::Log("\r\n");
    }
    if (t.halted && !VcpuHasWork(k)) return 1;
    if (const uint64_t w = __atomic_exchange_n(&t.wake_at, 0ull, __ATOMIC_RELAXED)) {
        const uint64_t stamp = VMExitHandler::GuestClockNs();
        const uint64_t d = stamp > w ? stamp - w : 0;
        VmTrace::cpu[k].woke(d);
        t.wakes++; t.wake_ns += d; if (d > t.wake_max) t.wake_max = d;
    }

    alignas(16) uint8_t host_fx[512];
    asm volatile("fxsave64 %0" : "=m"(host_fx) : : "memory");
    uint64_t user_cr3;                                           // every exit lands on the kernel's own page tables
    asm volatile("mov %%cr3, %0" : "=r"(user_cr3));
    if (!VMM::LoadHere(c)) { SerialLogger::Log("[vcpu] load failed\r\n"); vm_state = VM_STATE_CRASHED; return 1; }
    t.runs++;
    const uint32_t cpu = SMP::CpuIndex();
    uint64_t now = VMExitHandler::GuestClockNs();
    if (g_trace && now < t.out_ns) t.backwards++;
    if (t.out_ns && t.out_ready) t.steal_ns += now - t.out_ns;
    if (StealRec* r = steal_rec(t)) {
        const uint8_t old = __atomic_exchange_n(&r->preempted, (uint8_t)0, __ATOMIC_SEQ_CST);
        if (g_trace && (old & 2)) t.tlb_flushes++;
        if (old & 2) VMM::FlushVpid(c);                          // another vcpu asked for a tlb flush meanwhile
        r->version |= 1; asm volatile("" ::: "memory");
        r->steal = t.steal_ns; asm volatile("" ::: "memory");
        r->version++;
    }
    const uint64_t until = now + (uint64_t)g_slice_us * 1000ull;
    int ret = 0;
    for (;;) {
        if (vm_state != VM_STATE_RUNNING || !g_threads || t.initreq) { ret = 0; break; }
        pv_eoi_check(k);
        now = VMExitHandler::GuestClockNs();
        uint64_t due = VLapic::DueNs(k);
        if (due && due <= now) { VLapic::FireDue(k, now); due = VLapic::DueNs(k); }
        if (t.halted) {
            if (t.pvkick) { t.pvkick = 0; t.halted = 0; }
            else if (!t.halt_off && (VLapic::Pending(k) >= 0 || (k == 0 && PicPending()))) t.halted = 0;
            else {
                // the next event is often only microseconds away (an ipi answer, a disk completion),
                // so look a little before the thread parks. a booting guest wakes its cpus thousands
                // of times, and parking and waking a thread cost about 3 ms each time: eight cpus took
                // 31 s to boot, 11 s when they looked longer.
                const bool booting = !g_poll_fixed && !VMHost::AgentReady() && VMExitHandler::GuestClockNs() < 60000000000ull;
                const uint64_t stop = tsc() + VMExitHandler::NsToTsc((uint64_t)(booting ? 5000u : g_poll_us) * 1000ull);
                bool hit = false;
                while (tsc() < stop) { if (VcpuHasWork(k)) { hit = true; break; } asm volatile("pause"); }
                if (hit) { t.polls++; continue; }
                ret = 1; break;
            }
        }
        if (now >= until) { ret = 0; break; }
        VcpuInject(c, k);
        pv_eoi_arm(k);
        if (g_have_timer) {
            uint32_t want = 0xFFFFFFFFu;
            if (due) { const uint64_t d = (VMExitHandler::NsToTsc(due - now) >> g_rate) + 1; want = d > 0xFFFFFFFEull ? 0xFFFFFFFEu : (uint32_t)d; }
            if (want != c->timer_ticks) { c->timer_ticks = want; VMM::VMWrite(0x482E, want); }
        }
        asm volatile("cli" ::: "memory");
        __atomic_store_n(&t.in_guest, cpu + 1, __ATOMIC_SEQ_CST);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        // the last look: whoever posts something after this sees in_guest and sends an ipi, which with
        // interrupts off waits until the entry and then ends it
        const uint32_t gen = __atomic_load_n(&g_gen, __ATOMIC_SEQ_CST);
        if (g_cpu_gen[cpu] != gen) { EPTManager::InvalidateEPT(); g_cpu_gen[cpu] = gen; }
        const bool late = vm_state != VM_STATE_RUNNING || t.initreq ||
                          (!c->win_on && !c->inj_valid && (VLapic::Pending(k) >= 0 || (k == 0 && PicPending())));
        int er = 0;
        if (!late) er = VMM::EnterLoaded(c);
        __atomic_store_n(&t.in_guest, 0u, __ATOMIC_SEQ_CST);
        __atomic_add_fetch(&t.left, 1u, __ATOMIC_SEQ_CST);
        StallRec::Guest(cpu, true);                              // the tick that lands here interrupted the guest
        asm volatile("sti; nop; nop" ::: "memory");
        StallRec::Guest(cpu, false);
        if (late) continue;
        if (er < 0) { vm_state = VM_STATE_CRASHED; ret = 1; break; }
        t.exits++;
        const uint32_t reason = c->exit_reason & 0xFFFF;
        g_reason[reason < 70 ? reason : 69]++;
        bool give_up = false;
        if (VcpuFastExit(c, k, reason, &give_up)) {
            if (give_up) { ret = 0; break; }
            continue;
        }
        if (reason == EXIT_REASON_IO_INSTR) t.port = (uint32_t)(c->exit_qualification >> 16) & 0xFFFF;
        VcpuSlowExit(c, k);
        if (vhalted[k]) { vhalted[k] = false; t.halt_off = 0; t.halted = 1; }
        c->win_on = (VMM::VMRead(VMCS_PROC_BASED_CONTROLS) & PROC_INT_WINDOW_EXIT) != 0;
        if (k != 0 && PicPending()) VcpuKick(0);                 // a device raised its line for vcpu 0
    }
    t.out_ns = VMExitHandler::GuestClockNs();
    t.out_ready = ret == 0;
    if (StealRec* r = steal_rec(t)) __atomic_store_n(&r->preempted, (uint8_t)1, __ATOMIC_SEQ_CST);
    // only the owning vcpu can read a live VMCS. the last slice is saved for the host
    // heartbeat.
    t.flags = (uint32_t)VMM::VMRead(VMCS_GUEST_RFLAGS);
    t.reason = c->exit_reason & 0xFFFF;
    if (g_trace) t.rsp = VMM::VMRead(VMCS_GUEST_RSP);
    t.rip = VMM::VMRead(VMCS_GUEST_RIP);
    VMM::PutHere(c);
    asm volatile("mov %0, %%cr3" : : "r"(user_cr3) : "memory");
    asm volatile("fxrstor64 %0" : : "m"(host_fx) : "memory");
    if (ret == 0) t.yields++; else t.parks++;
    return ret;
}

int64_t Hypervisor::VcpuCall(Process* who, uint32_t op, uint64_t a) {
    if (!who || !g_owner_as || who->address_space != g_owner_as) return -1;   // only the program this file started
    if (op == 0) return g_threads ? nvcpus : 0;
    if (op == 2) {                                               // a disk worker
        if (a >= (uint64_t)VBlk::WORKER_COUNT) return 2;
        if (!g_threads) return 2;
        if (VBlk::Work((uint32_t)a)) return 0;
        return LinuxSyscall::VcpuPark(VBlk::WORKER_KEY + (uint32_t)a);
    }
    if (op != 1 || a >= HV_MAX_VCPU) return -22;
    const int r = VcpuRun((int)a);
    if (r == 0 && g_th[a].short_mem) return 3;                   // sleep a little, then touch it again
    if (r == 1) {
        g_th[a].parking = 1;
        return LinuxSyscall::VcpuPark((uint32_t)a);
    }
    return r;
}
bool Hypervisor::VcpuReady(uint32_t k) {
    if (k >= VBlk::WORKER_KEY) return !g_threads || VBlk::HasQueued();
    return k >= (uint32_t)nvcpus || VcpuHasWork((int)k);
}

// the vm host's side of a slice: devices, timers of parked vcpus, and whether the guest is still there.
// returns how long the host thread may sleep.
VMState Hypervisor::RunSliceThreads(uint32_t* sleep_ms) {
    *sleep_ms = 1;
    if (vm_state != VM_STATE_RUNNING && vm_state != VM_STATE_PAUSED) return vm_state;
    if (g_spawned && !Userspace::DetachedAlive(g_h)) {
        SerialLogger::Log("[vcpu] the vcpu program is gone\r\n");
        return vm_state = VM_STATE_CRASHED;
    }
    HostTick();
    VBlk::Nudge();
    const uint64_t now = VMExitHandler::GuestClockNs();
    static uint64_t off_since = 0;                                // guest clock, ns
    bool running = false;
    for (int k = 0; k < nvcpus; k++) {
        Th& t = g_th[k];
        if (!t.started) continue;
        if (!t.halted) { running = true; continue; }
        if (t.halt_off) continue;
        // a stale kick is harmless.
        const uint64_t due = VLapic::DueNs(k);
        if (due && due <= now) { VcpuKick(k); running = true; }
    }
    if (PicPending()) VcpuKick(0);
    if (reboot_requested) { reboot_requested = false; vm_state = VM_STATE_REBOOTING; }
    if (!running && g_th[0].started && g_th[0].halted && g_th[0].halt_off && !VcpuHasWork(0)) {
        // powered off means every started vcpu halted with interrupts off, and stayed so. vcpu 0 alone
        // is not enough: linux waits for a paravirtual spinlock with exactly that hlt until the holder
        // kicks it, and the states above are read one by one while they change
        bool all_off = true;
        for (int k = 1; k < nvcpus; k++) {
            const Th& t = g_th[k];
            if (t.started && !(t.halted && t.halt_off && !t.pvkick)) all_off = false;
        }
        if (!all_off) {
            static uint32_t said = 0;
            if (said < 8) { said++; SerialLogger::Log("[vcpu] cpu 0 halted with interrupts off, others have not: guest still on\r\n"); }
            off_since = 0;
        } else if (!off_since) off_since = now;
        else if (now - off_since >= 100000000ull) {
            SerialLogger::Log("[vmhost] guest hlt with interrupts off (threads)\r\n");
            off_since = 0;
            vm_state = VM_STATE_HALTED;
        }
    } else off_since = 0;
    return vm_state;
}

bool Hypervisor::ThreadsWanted() {
    return VMM::GetType() == VIRT_INTEL_VTX && Scheduler::SchedV2() && Userspace::CanSpawnDetached() &&
           !HasFlag("kurono.vm.vcpus=reserved") && VMHost::ThreadsAllowed();
}

// started from CreateVM, before the guest's tables are built
bool Hypervisor::VcpuThreadsStart() {
    for (int k = 0; k < nvcpus; k++) VMM::GiveAvx(vcpus[k]);
    for (int k = 0; k < HV_MAX_VCPU; k++) { Th& t = g_th[k]; const uint32_t left = t.left; t = Th(); t.left = left; }
    for (auto& r : g_reason) r = 0;
    for (uint32_t i = 0; i < SMP_MAX_CPUS; i++) g_cpu_gen[i] = 0;
    for (uint32_t i = 0; i < SMP_MAX_CPUS; i++) VMExitHandler::SetTscOffset(i, 0);
    g_trace = HasFlag("kurono.vmdebug=1");
    g_slice_us = FlagNum("kurono.vm.slice", 5000);
    g_poll_us = FlagNum("kurono.vm.haltpoll", 0xFFFFFFFFu);
    g_poll_fixed = g_poll_us != 0xFFFFFFFFu;
    if (!g_poll_fixed) g_poll_us = 30;
    PV_FEATURES = HasFlag("kurono.vm.pv=0") ? 0u : ((1u << 5) | (1u << 6) | (1u << 7) | (1u << 9) | (1u << 11));   // steal time, pv eoi, unhalt, tlb flush, ipis
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/kvcpud", "linux-guest");
    if (!p) { SerialLogger::Log("[vcpu] /usr/bin/kvcpud does not load, reserved cpus instead\r\n"); return false; }
    g_owner_as = p->address_space;
    VBlk::AsyncStart();
    g_threads = true;                                            // before the program asks how many
    VLapic::SetKick(VcpuKick);
    const char* av[] = { "kvcpud", nullptr };
    const char* ev[] = { "PATH=/usr/bin", nullptr };
    const int sr = Userspace::SpawnDetached(p, av, ev, 0, 0, &g_h);
    if (sr < 0) {
        SerialLogger::Log("[vcpu] the vcpu program did not start, rc="); SerialLogger::LogDec(sr); SerialLogger::Log("\r\n");
        g_threads = false; g_owner_as = 0; VLapic::SetKick(nullptr);
        return false;
    }
    g_spawned = true;
    SerialLogger::Log("[vcpu] "); SerialLogger::LogDec(nvcpus); SerialLogger::Log(" guest cpus on schedulable threads\r\n");
    return true;
}

void Hypervisor::VcpuThreadsStop() {
    if (!g_threads) return;
    g_threads = false;                                           // every call ends with "over" from here
    const uint64_t t0 = Timer::GetRealMs64();
    for (;;) {
        bool any = false;
        for (int k = 0; k < nvcpus; k++) {
            if (__atomic_load_n(&g_th[k].in_guest, __ATOMIC_SEQ_CST)) SMP::KickCpu(g_th[k].in_guest - 1);
            else LinuxSyscallVcpuWake((uint32_t)k);
            if (__atomic_load_n(&g_th[k].busy, __ATOMIC_SEQ_CST)) any = true;
        }
        for (int i = 0; i < VBlk::WORKER_COUNT; i++) LinuxSyscallVcpuWake(VBlk::WORKER_KEY + (uint32_t)i);
        if (!any && !Userspace::DetachedAlive(g_h)) break;
        if (Timer::GetRealMs64() - t0 > 3000) { SerialLogger::Log("[vcpu] the vcpu program is slow to leave\r\n"); break; }
        Scheduler::SleepMs(1);
    }
    while (__atomic_load_n(&g_th[0].busy, __ATOMIC_SEQ_CST) && Timer::GetRealMs64() - t0 < 10000) Scheduler::SleepMs(1);
    Userspace::ReapDetached(g_h);
    g_spawned = false; g_owner_as = 0;
    VLapic::SetKick(nullptr);
    VcpuStats();
    VBlk::AsyncStats();
}

void Hypervisor::VcpuStats() {
    uint64_t ex = 0, ru = 0, pa = 0, yi = 0, po = 0, wk = 0, wn = 0, wm = 0;
    int up = 0;
    for (int k = 0; k < nvcpus; k++) { const Th& t = g_th[k]; ex += t.exits; ru += t.runs; pa += t.parks; yi += t.yields; po += t.polls; up += t.started ? 1 : 0; wk += t.wakes; wn += t.wake_ns; if (t.wake_max > wm) wm = t.wake_max; }
    SerialLogger::Log("[vcpu] cpus="); SerialLogger::LogDec(up); SerialLogger::Log("/"); SerialLogger::LogDec(nvcpus);
    SerialLogger::Log(" exits="); SerialLogger::LogDec((int)ex);
    SerialLogger::Log(" stays="); SerialLogger::LogDec((int)ru);
    SerialLogger::Log(" halts="); SerialLogger::LogDec((int)pa);
    SerialLogger::Log(" yields="); SerialLogger::LogDec((int)yi);
    SerialLogger::Log(" pollhits="); SerialLogger::LogDec((int)po);
    SerialLogger::Log(" wake_us="); SerialLogger::LogDec((int)(wk ? wn / wk / 1000 : 0)); SerialLogger::Log(" max="); SerialLogger::LogDec((int)(wm / 1000));
    uint64_t pveoi = 0; for (int k = 0; k < nvcpus; k++) pveoi += g_th[k].pv_eoi;
    SerialLogger::Log(" pv_eoi="); SerialLogger::LogDec((int)pveoi);

    SerialLogger::Log(" by reason:");
    for (int i = 0; i < 70; i++) if (g_reason[i]) { SerialLogger::Log(" "); SerialLogger::LogDec(i); SerialLogger::Log("="); SerialLogger::LogDec((int)g_reason[i]); }
    SerialLogger::Log("\r\n");
    if (!g_trace) return;
    const uint64_t now = VMExitHandler::GuestClockNs();
    for (int k = 0; k < nvcpus; k++) {
        const Th& t = g_th[k];
        auto num = [](const char* label, uint32_t value) {
            SerialLogger::Log(label); SerialLogger::LogDec((int)value);
        };
        num("[vcpu-state] cpu=", k);
        SerialLogger::Log(" rip="); SerialLogger::LogHex64(t.rip);
        SerialLogger::Log(" rsp="); SerialLogger::LogHex64(t.rsp);
        num(" IF=", (t.flags >> 9) & 1);
        num(" started=", t.started); num(" hlt=", t.halted); num(" off=", t.halt_off);
        num(" parking=", t.parking); num(" busy=", t.busy); num(" in_guest=", t.in_guest);
        num(" ready=", VcpuHasWork(k)); num(" parks=", t.parks); num(" runs=", t.runs);
        num(" kicks=", __atomic_load_n(&t.kicks, __ATOMIC_RELAXED));
        num(" pv=", __atomic_load_n(&t.pv_wakes, __ATOMIC_RELAXED));
        num(" pv_pending=", t.pvkick); num(" tlb=", t.tlb_flushes); num(" backwards=", t.backwards);
        num(" exit=", t.reason); num(" port=", t.port);
        SerialLogger::Log(" now="); SerialLogger::LogHex64(now);
        SerialLogger::Log(" due="); SerialLogger::LogHex64(VLapic::DueNs(k));
        for (uint32_t base = 0x200; base; base -= 0x100) {
            SerialLogger::Log(base == 0x200 ? " irr=" : " isr=");
            for (int i = 7; i >= 0; i--) SerialLogger::LogHex(VLapic::Read(k, base + i * 16));
        }
        SerialLogger::Log("\r\n");
    }
}

// end of file.
