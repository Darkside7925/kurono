#pragma once
#include "../kernel/types.h"

// this is kurono smp, multi-core support: it enables the local apic, enumerates
// the cpus (acpi madt, with a cpuid or sequential fallback), and builds the
// per-cpu data blocks; sipi starts the application processors.

#define SMP_MAX_CPUS 32

struct Process;        // fwd - set per-cpu in the scheduler phase
struct InterruptFrame; // fwd - ApIdleFrame fills one for the syscall exit path

//  one of these per logical cpu, indexed by a dense cpu index (0 = bsp). the
//  apic-id -> index map lets a running cpu find its own block in O(1).
struct PerCpu {
    // THESE TWO MUST STAY AT OFFSETS 0 AND 8 - the SYSCALL entry stub reads them
    // gs-relative (gs base = &this PerCpu, set via swapgs) so that two cores can
    // syscall at once without sharing one global kernel stack.
    uint64_t user_rsp_save;      // offset 0: scratch for the user rsp at entry
    uint64_t kernel_rsp;         // offset 8: this cpu's syscall kernel stack
    uint32_t cpu_index;          // dense index, 0 = bsp
    uint32_t apic_id;            // hardware local apic id
    volatile uint32_t online;    // 0 until the cpu marks itself running
    uint64_t kernel_stack_top;   // this cpu's idle/bring-up stack
    void*    arch;               // per-cpu gdt+tss block (later)
    Process* current;            // process currently on this cpu
};

static_assert(__builtin_offsetof(PerCpu, user_rsp_save) == 0,
              "syscall stub reads the user-rsp scratch at gs:0 (satoru)");
static_assert(__builtin_offsetof(PerCpu, kernel_rsp) == 8,
              "syscall stub reads the kernel rsp at gs:8 (satoru)");

//  acpi root pointer handed over by the bootloader (multiboot2 tag 14/15, built
//  by the uefi loader from the efi configuration table). uefi has no legacy
//  0xe0000 rsdp, so without this the madt is invisible there. the rsdp is
//  copied into kernel-owned static memory; Rsdp() returns its address or 0.
namespace BootAcpi {
    void     SetRsdp(const uint8_t* src, uint32_t avail);  // validates + copies
    void     SetEfiBoot();                                 // mb2 tag 12 seen
    // the efi system table pointer, so hal can call the runtime reset service.
    void     SetSystemTable(uint64_t st);
    uint64_t SystemTable();
    uint64_t Rsdp();
    bool     IsEfiBoot();
    // mb2 tag 0x4B41 from the efi loader: the acpi tables as seen before AND after
    // ExitBootServices. Rsdp() returns the post-EBS set when it is valid, unless
    // kurono.acpi.early=1 (SetEarly(true)) asks for the pre-EBS copy.
    void     SetDualTag(const uint8_t* tag, uint32_t size);
    void     SetEarly(bool early);
    void     Report();          // [acpiboot] lines (idempotent per call site)
    uint64_t NewRsdp();         // post-EBS rsdp copy, 0 if none/invalid
    uint64_t OldRsdp();         // pre-EBS rsdp copy, 0 if none
    bool     UsingNew();
    uint64_t DmarHint();        // a DMAR table address the loader saw in either set, 0 if none
    uint64_t FwRsdp();          // the firmware's own rsdp address (the set Rsdp() uses), 0 if the loader did not say
}

class SMP {
public:
    // cap on cpus registered (kurono.maxcpus=N). 0 = default policy (8 on efi
    // boots, SMP_MAX_CPUS otherwise). call before Init.
    static void SetMaxCpus(uint32_t n);
    // kurono.x2apictest=1: force the bsp into x2apic first so the disable path runs;
    // =2: also treat x2apic as hardware-locked so the msr-driven lapic path runs.
    static void SetX2apicTest(int mode);
    // kurono.madttest=1: parse a fabricated madt (type 0 + type 9 + dup + hotplug +
    // id>=255) and log the verdict; touches no real cpu state.
    static void SelfTestMadt();

    // bsp-side: enable the lapic, parse topology, register the bsp as cpu 0. safe
    // to call even on a single-core machine (it just registers the bsp).
    static void Init();

    static uint32_t CpuCount();        // logical cpus discovered
    static uint32_t OnlineCount();     // cpus that have marked themselves online
    // kernel stack bytes handed to the application processors at bring-up (boot census).
    static uint64_t KernelStackBytes();
    // containment park: a cli-hlt'ed cpu can never ack a tlb ipi again, but it
    // still counted as online - so EVERY later BroadcastTlbFlush burned its full
    // 20ms timeout (under kls_lock for mprotect/munmap) and the flush epoch
    // never advanced, degrading the frame quarantine for the rest of the
    // session. call this right before parking so want-counts shrink.
    static void     MarkSelfOffline();

    static uint32_t ApicId();          // calling cpu's local apic id (reads the lapic)
    static uint32_t CpuIndex();        // calling cpu's dense index (via the apic-id map)
    static PerCpu*  Current();         // per-cpu block for the calling cpu
    static PerCpu*  ByIndex(uint32_t i);

    // point this cpu's KERNEL_GS_BASE at its PerCpu block so the SYSCALL stub can
    // reach gs:0 / gs:8 after swapgs. called by the bsp + every ap.
    static void SetupGsBase();

    // xapic register access - the lapic mmio window is identity-mapped.
    static uint32_t LapicRead(uint32_t reg);
    static void     LapicWrite(uint32_t reg, uint32_t val);
    static void     LapicEnable();     // spurious-int vector reg: set enable + vector

    // bring up the application processors.
    static void StartAPs();
    // init + startup ipi at page vector << 12: the bring-up, and the way back from sleep
    static void StartCpuAt(uint32_t idx, uint8_t vector);
    static void SendIpi(uint32_t idx, uint8_t vec);
    static void DelayUs(uint32_t us);   // tsc spin, no interrupts needed

    // cooperative user-thread dispatch on the application processors. when enabled,
    // each ap claims fresh Ready user processes (affinity-permitting) off the
    // ready_queue and runs them in ring-3 beside the bsp. default off parks the aps on a normal boot.
    static void SetApUserSched(bool on);
    static bool ApUserSched();

    // smp thread dispatch: when enabled, each ap resumes ready sibling threads of
    // multi-threaded processes (clone threads with a saved user frame,
    // affinity-permitting), beside the chrome main. default off; kurono.apthreads=1 turns it on.
    static void SetApThreadSched(bool on);
    static bool ApThreadSched();

    // logs once per place when c code runs on a stack that is not on a 16 byte
    // boundary. call it first thing in a function that is entered by a hand made frame.
    static void CheckStack(int place);
    static void ApIdleFrame(InterruptFrame* f);

    // switch this cpu to the kernel address space before idling or parking. an idle cpu never sits
    // on a dead process's root, because the reaper can destroy it and recycle its page tables while
    // this cpu still walks them.
    static void LoadKernelCr3();
    static uint64_t KernelCr3();   // the kernel root LoadKernelCr3 loads, 0 before StartAPs

    // tlb shootdown: ipi (vector 0x41) every OTHER online cpu to reload cr3,
    // then wait (bounded, with re-ipi retries) for their acks. call after
    // unmapping/reprotecting user pages of an address space whose threads may
    // run on other cores; no-op with a single online cpu.
    static void BroadcastTlbFlush();
    static void HandleTlbIpi();   // receiver side: reload cr3 + ack
    // the cpus that run this address space, and only those, drop their translations before this
    // returns. true: all of them did (or none runs it). false: one did not answer in max_ms.
    static bool FlushSpace(uint64_t root, uint32_t max_ms, uint64_t* round = nullptr);   // round: a stamp (TlbFlushStartSeq) below it was taken before this flush began
    static void FlushSpaceStats(uint64_t* calls, uint64_t* ipis, uint32_t* late, uint32_t* max_us);
    // count of shootdowns that gave up unacknowledged (a peer held IF off for more
    // than 20 ms). each leaves a stale peer and the unmapped va is reused immediately,
    // so a lost-write wedge is possible.
    static uint32_t TlbFlushTimeouts();

    // flush epochs for the user-frame quarantine: a freed frame is only safe to
    // reuse once a shootdown that STARTED after the frame's pte was cleared has
    // been acked by EVERY other online cpu (a full cr3 reload everywhere wipes
    // any stale translation). start-seq bumps at each broadcast entry; full-seq
    // records the highest start-seq whose acks all arrived.
    static uint64_t TlbFlushStartSeq();
    static uint64_t TlbFlushFullSeq();
    // an IF-off waiter (a kernel-mode #PF waiting on an mm stripe, a broadcast
    // lock waiter, ...) must service a pending flush round itself: reload cr3,
    // ack the current round, IF off. otherwise the round waits its 20 ms bound
    // for an ack this cpu cannot send and full-seq never advances (unproven
    // quarantine/epilogue). no-op outside sched=2 (per-cpu round acks).
    static void ServicePendingTlbInline();

    // sched=2 cpu scaling: an idle ap halts instead of polling the scheduler lock
    // every 50us; KickOneIdle wakes one halted ap with the resched ipi (vector 0x42).
    static void KickOneIdle();
    // retune the calling ap's lapic tick (kurono.svccpu service cpus run 1 khz).
    static void SetLapicTickHz(uint32_t hz);
    // the bsp's 1 khz scheduler tick from its own lapic timer on vector 32 instead
    // of the pit through the 8259 (extint on lint0). mode 0 = auto (2+ cpus online
    // and an always-running lapic timer), 1 = force, -1 = keep the pit
    // (kurono.bsptick=pit). call once after StartAPs, interrupts off.
    static void StartBspLapicTick(int mode);
    static bool BspLapicTickActive();
    static void TestSelfIpi(uint8_t vec);   // kurono.straytest: fixed ipi to this cpu
    // freeze recorder: NMI probe to every other online cpu / a test-only local
    // apic timer in NMI delivery mode
    static void SendNmiToOnlineExceptSelf();
    static void SendNmi(uint32_t cpu);
    static bool ArmNmiTimerThisCpu(uint32_t period_ms);
    static bool KickIdleFor(const Process* p);   // wake an idle ap that may run p
    // sched=2: interrupt one cpu with the resched ipi (vector 0x42), so a pending
    // signal or kill is taken at its ring-3 return now.
    static void KickCpu(uint32_t idx);
    // sched=2: CpuIndex() reads IA32_TSC_AUX (index+1, via rdtscp) instead of
    // the lapic id register, which is an mmio read (a vm exit under kvm) on
    // every call - and CpuIndex sits on every syscall and lock path. call on
    // the bsp after Init; aps program their own in ap_entry.
    static void EnableFastCpuIndex();
    static bool DebugIdle(uint32_t idx);   // sched=2 halted-idle flag, diagnostics

    // firmware IA32_TSC_ADJUST sanitize (see smp.cpp). the bsp calls this once, before anything keeps
    // a tsc base. every ap does its own in ap_entry. fix=false (kurono.tscadjust=0) only records and
    // logs the values. inject_test (kurono.tscadjust.test=1) first writes a value a firmware can leave
    // behind, so the path can be tested in qemu.
    static void TscAdjustBoot(bool fix, bool inject_test);
    static int64_t TscAdjustFirmware(uint32_t idx);   // what the firmware left on that cpu
    static bool TscAdjustKept();                      // nonzero values were left in place

    // the cr0 and cr4 policy, the same on the bsp and every ap. CR0.WP makes a ring-0 write to a
    // read-only user page fault, so a copy into a copy-on-write page goes through the cow path.
    // kurono.wp=1 turns WP on everywhere; off, each cpu keeps what it booted with. security bits too.
    static void CrPolicyBsp(bool wp_on, uint64_t cr4_set);
    static void ApplyCrPolicyAp();
    static bool WpOn();
    // a ring-0 write fault on a present user page no handler resolved. there is no fixup table to
    // return -EFAULT, so with WP on this logs the site and performs the store as if WP were off,
    // suspending WP until the next interrupt not on that store. a stale read-only entry is retried.
    static bool WpKernelWriteFallback(uint64_t cr2, uint64_t rip, uint64_t pte_flags);
    static void WpRearm(uint64_t interrupted_rip);
};
// end of file.
