// kurono os - hypervisor / vm lifecycle manager
// a type 1 (bare-metal) hypervisor. It handles:
//   hardware virtualization (vt-x / amd-v)
//   extended page tables (ept / npt)
//   virtual device emulation
//   linux guest booting
//   the vm-exit handling loop
//   interrupt injection
//   i/o port and msr bitmaps
//
// This is the top-level component. It ties the virtualization subsystems together.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "vmm.h"
#include "ept.h"
#include "vmexit.h"
#include "vdevices.h"
#include "vserial.h"
#include "vdisk.h"
#include "guest_mem.h"
#include "linux_boot.h"
#include "alpine_data.h"
#include "debian_data.h"

enum VMState {
    VM_STATE_UNINITIALIZED = 0,
    VM_STATE_CREATED,           // vm created, not yet started
    VM_STATE_RUNNING,           // vm is actively executing
    VM_STATE_PAUSED,            // vm is paused
    VM_STATE_HALTED,            // guest executed hlt / shutdown
    VM_STATE_CRASHED,           // guest triple-faulted or fatal error
    VM_STATE_REBOOTING,         // guest requested reboot
    VM_STATE_DESTROYED          // vm destroyed, resources freed
};

enum LinuxGuestProfile {
    LINUX_GUEST_ALPINE = 0,
    LINUX_GUEST_DEBIAN = 1,
};

struct VMConfig {
    uint32_t ram_mb;            // guest ram in mb (default: 16)
    uint32_t disk_size_mb;      // virtual disk in mb (default: 8)
    bool     enable_serial;     // enable virtual com1
    bool     enable_disk;       // enable virtual ide disk
    bool     enable_apic;       // enable virtual apic
    bool     single_lapic = false; // one Linux CPU can use the same timer as an SMP guest
    bool     enable_gpu;        // virtio-gpu framebuffer window
    uint32_t timer_tick_us;     // virtual timer tick interval (microseconds)
    const char* cmdline;        // kernel command line

    // default constructor
    void SetDefaults() {
        ram_mb         = 16;
        disk_size_mb   = 8;
        enable_serial  = true;
        enable_disk    = true;
        enable_apic    = true;
        timer_tick_us  = 1000; // 1 ms
        enable_gpu     = true;
        cmdline        = "console=ttyS0 earlyprintk=serial,ttyS0,115200 "
                         "root=/dev/sda rw init=/bin/sh nokaslr noapic "
                         "nosmp noacpi";
    }
};

// a linux guest for PrepareLinuxGuest
struct LinuxGuestSpec {
    const char*    name;            // "alpine"
    const uint8_t* kernel;          // bzimage
    uint32_t       kernel_size;
    const uint8_t* initrd;
    uint32_t       initrd_size;
    const char*    cmdline;
    uint32_t       ram_mb;
    uint64_t       disk_lba;        // virtio-blk backing (nvme extent), 0 bytes = none
    uint64_t       disk_bytes;
    const char*    disk_id;
    bool           net;             // virtio-net + nat
    bool           gpu;             // virtio-gpu window
    bool           no_chunks;       // the disk is exactly the image: no chunk files (the setup's builder)
    bool           cow;             // the disk is CowDisk over the user's own partition (virt/ownlinux.cpp)
    bool           single_lapic;    // opt in on kernels that boot with an MP table
    bool           flush_dev;       // guest flushes reach the nvme (own partition, write-through)
    bool           efi_dev;         // a second virtio-blk disk: My Linux's own copy of its EFI files
    const char*    efi_id;          // its serial
};

struct VMStats {
    uint32_t total_exits;
    uint32_t io_exits;
    uint32_t mmio_exits;
    uint32_t irq_injections;
    uint32_t hlt_exits;
    uint32_t run_cycles;
    uint32_t tick_count;
    uint64_t guest_tsc;
    uint32_t serial_bytes_tx;
    uint32_t serial_bytes_rx;
    uint32_t disk_reads;
    uint32_t disk_writes;
};

constexpr uint32_t IO_BITMAP_SIZE = 65536 / 8; // 8192 bytes = 8 kb
// two 4 kb pages: bitmap a (ports 0x0000-0x7fff), bitmap b (0x8000-0xffff)
constexpr uint32_t IO_BITMAP_A_SIZE = 4096;
constexpr uint32_t IO_BITMAP_B_SIZE = 4096;

// covers msr ranges 0x00000000-0x00001fff and 0xc0000000-0xc0001fff
// 1 bit per msr, read/write separate = 4 * 1024 bytes
constexpr uint32_t MSR_BITMAP_SIZE  = 4096;

constexpr int HV_MAX_VCPU = 32;      // = VLAPIC_MAX
struct Process;

//  hypervisor - the main vm lifecycle manager
class Hypervisor {
public:
    // vcpus on schedulable threads (virt/vcpu_run.cpp)
    static bool     Threads() { return g_threads; }
    static int64_t  VcpuCall(Process* who, uint32_t op, uint64_t a);   // the kvcpud program's one call
    static bool     VcpuReady(uint32_t k);       // is there anything for a parked vcpu
    static bool     VcpuMsrWrite(vCPU* c, uint32_t msr, uint64_t v);
    static void     VcpuStats();                 // one [vcpu] line
    static bool     PvOn();
    static const char* WhyNot() { return why_not; }   // the last PrepareLinuxGuest that said no, in words
    static void     ForceWhyNot(int r) { force_why = r; why_not = ""; }   // kurono.vmrefusetest
    static bool     GuestAvx() { return g_threads && VMM::AvxOk(); }
    static bool     PicPending();                // an 8259 interrupt waits for guest cpu 0
    static uint32_t PV_FEATURES;                 // kvm feature bits the guest is offered
    static uint64_t ArchCaps();
    static bool     ThreadsWanted();
    static bool     HasFlag(const char* token);  // a word on the boot command line
    static uint32_t FlagNum(const char* key, uint32_t def);
    static bool Init();
    static bool IsAvailable();

    static bool CreateVM(const VMConfig& config);
    static void DestroyVM();
    static VMState GetState() { return vm_state; }

    // creates a vm configured for alpine, loads embedded kernel + initramfs,
    // and enters the vm run loop.  returns true if the vm ran successfully.
    static bool BootAlpine();

    // boot alpine and run limited cycles to capture boot output,
    // then extract driver information from /proc and /sys via serial.
    // max_boot_exits: how many vm exits to run during initial boot
    static bool BootAlpineWithExtraction(uint32_t max_boot_exits = 50000);

    // creates a vm configured for debian minbase, loads the shared embedded
    // linux kernel plus embedded debian ext4 rootfs, and captures initial
    // boot output over the serial bridge.
    static bool BootDebianWithExtraction(uint32_t max_boot_exits = 75000);

    // after alpine is booted, send commands via serial to enumerate
    // its drivers, modules, and hardware - register them into kurono's
    // linuxdriverframework.
    static int  ExtractAlpineDrivers();

    // background vm host support (see vm_host.cpp)
    // create a linux vm from spec (kernel, initramfs, cmdline, ram, virtio disk,
    // console and net) and set up its first entry; does not run it. must be
    // called on the thread that will run the vm.
    static bool PrepareLinuxGuest(const struct LinuxGuestSpec& spec);
    // a multiboot2 ELF64 kernel (a Kurono build) as the guest: com1 only, no
    // virtio devices, a framebuffer in guest RAM (see mb2_boot.h).
    static bool PrepareMultiboot2Guest(const uint8_t* elf, uint64_t size, const char* cmdline, uint32_t ram_mb);
    // the debian guest spec (DEBKERN.BIN / DEBINIT.BIN / DEBIAN.IMG)
    static bool DebianPrepare(uint32_t ram_mb = 768, bool debug = false);
    // run the guest for about budget_us of real time. time passes inside the
    // guest as it does outside (devices tick by elapsed host time); an idle
    // (hlt, nothing pending) guest returns early with *idle set so the host
    // thread can sleep. a guest that halts with interrupts off has powered
    // off: the state becomes VM_STATE_HALTED.
    static VMState RunSlice(uint32_t budget_us, bool* idle);
    static uint32_t HostSleepMs() { return host_sleep_ms; }   // after an idle slice
    // lazy guest ram: back and map the 2 mb chunk holding gpa. false if gpa is not
    // unmapped high ram (already mapped, mmio, out of range) or the host has no memory
    static bool LazyMapRAM(uint64_t gpa);
    // free page report: give every lazy chunk wholly inside [gpa, gpa+len) back to the host.
    // returns the bytes released
    static bool PvEoiExchange(uint64_t gpa, uint8_t value, uint8_t* old);   // under the ept lock
    static uint64_t ReleaseGuestRam(uint64_t gpa, uint64_t len);
    static uint64_t ReleaseGuestPages(const uint32_t* pfn, int n);   // at most 256
    static void     FlushGuestTlbs();
    // smp guest (kurono.vm.smp=N): number of vcpus for the next vm, the one running now
    static void SetGuestCpus(int n);
    // virtual guest disk size in gb for the next vm: image + chunk files (0 = just the image)
    static void SetDiskVirtualGb(uint32_t gb);
    static int  GuestCpus();
    static int  CurrentVcpu();
    // hlt exit hook
    static void NoteHalt() { guest_halted = true; vhalted[cur_vcpu] = true; }
    static bool IsGuestHalted() { return guest_halted; }
    // lapic ipi delivery for init / sipi (called from the lapic emulation)
    static void NoteYield() { yield_req = true; }
    // parallel vcpus (kurono.vm.par=1): one kernel thread per vcpu on its own host cpu, a big vm lock
    // around every exit handler and device pump, the guest runs outside it
    static void ApMain(int k);
    static bool ParActive();
    static void ParLock();
    static void ParUnlock();
    static void KickVcpu(int c);
    static void DumpSmp();                 // per vcpu rip / mode, for kurono.vmdebug
    static void LapicIpi(int target, int mode, uint8_t vector);
    // reboot request from the guest (keyboard controller / port 0xcf9)
    static void NoteRebootRequest() { reboot_requested = true; }
    // the background vm host owns the vm: legacy synchronous entry points
    // (BootAlpine*, AlpineExec, DebianExec, the vm shell subcommands ...) and
    // any other thread must keep their hands off it.
    static void SetOwner(void* proc);
    static bool ForeignCaller();
    static bool IsOwned() { return owner_proc != nullptr; }
    static uint64_t GuestRIP();     // owner thread only
    static VMState RunAlpineCycles(uint32_t max_exits);
    static VMState RunDebianCycles(uint32_t max_exits);

    // send a shell command to the alpine guest via serial, run cycles
    // to let it execute, and capture the output.  returns bytes written
    // to out_buf.
    static int  AlpineExec(const char* cmd, char* out_buf, int out_max);
    static int  DebianExec(const char* cmd, char* out_buf, int out_max);

    // alpine state
    static bool IsAlpineBooted();
    static const char* GetAlpineBootLog();
    static int  GetAlpineBootLogLen();
    static bool IsDebianBooted();
    static const char* GetDebianBootLog();
    static int  GetDebianBootLogLen();

    // linux guest selection / integration state
    static void SetLinuxGuestEnabled(bool enabled);
    static bool IsLinuxGuestEnabled();
    static bool SetLinuxGuestProfile(LinuxGuestProfile profile);
    static LinuxGuestProfile GetLinuxGuestProfile();
    static const char* GetLinuxGuestProfileName();
    static bool CanSwitchLinuxGuestProfile();

    static bool LoadLinuxKernel(const uint8_t* bzimage, uint32_t size,
                                 const char* cmdline);
    static bool LoadInitrd(const uint8_t* data, uint32_t size);

    // runvm: enters the vm run loop. returns when the guest halts/crashes
    // or after max_exits exits (0 = unlimited).
    static VMState RunVM(uint32_t max_exits = 0);

    // runs one cycle: enter the guest, take the vm exit and handle it.
    // returns the resulting vm state.
    static VMState RunOneCycle();

    // pausevm / resumevm: pause/resume execution
    static void PauseVM();
    static void ResumeVM();

    static VirtualSerial& GetSerial()  { return serial; }
    static VirtualDisk&   GetDisk()    { return disk; }

    static bool InjectInterrupt(uint8_t vector);
    // a multiboot2 (kurono) guest is running: its lapic is the full VLapic
    // model even on one vcpu
    static bool Mb2Guest();
    // vm debug: guest rflags, interruptibility, pending entry injection and
    // the procbased controls, read on the vm host thread
    static void GuestIrqState(uint64_t* rflags, uint64_t* intr, uint64_t* inj, uint64_t* proc);
    static bool InjectException(uint8_t vector, bool has_error, uint32_t error);
    static void CheckAndInjectPendingIRQs();

    static bool HandleGuestIO(uint16_t port, bool is_out, uint8_t size,
                               uint32_t& value);

    static bool HandleGuestMMIO(uint64_t phys_addr, bool is_write,
                                 uint8_t size, uint32_t& value);

    static const VMStats& GetStats() { return stats; }
    static void ResetStats();

    static void DumpState();
    static void DumpGuestRegs();

    static int  ReadSerialOutput(char* buf, int max);
    static bool HasSerialOutput();

    static void SendSerialCommand(const char* cmd);
    static void SendSerialData(const uint8_t* data, int len);
    static int  DrainSerialOutput(char* buf, int max, int max_cycles);

private:
    static VMState   vm_state;
    static VMConfig  config;
    static vCPU*     vcpu;
    static bool      hw_available;

    static EPT_PML4* ept_root;
    static NPT_PML4* npt_root;

    static VirtualSerial serial;
    static VirtualDisk   disk;

    static uint8_t*  io_bitmap_a;
    static uint8_t*  io_bitmap_b;
    static uint8_t*  msr_bitmap;

    static VMStats   stats;

    static bool      guest_halted;
    static vCPU*     vcpus[HV_MAX_VCPU];
    static int       nvcpus, cur_vcpu, want_cpus;
    static uint8_t   ap_state[HV_MAX_VCPU];  // 0 = not started (wait for sipi), 1 = running
    static bool      vhalted[HV_MAX_VCPU];
    static bool      g_threads;
    static bool      VcpuHasWork(int k);
    static void      VcpuKick(int k);
    static void      VcpuIpi(int k, int mode, uint8_t vector);
    static void      VcpuFlushEpt();
    static void      VcpuControls(vCPU* c, int k);
    static void      VcpuHandOver();
    static bool      VcpuStartAt(vCPU* c, int k, uint8_t vec);
    static void      VcpuInject(vCPU* c, int k);
    static bool      VcpuFastExit(vCPU* c, int k, uint32_t reason, bool* give_up);
    static void      VcpuSlowExit(vCPU* c, int k);
    static int       VcpuRun(int k);
    static bool      VcpuThreadsStart();
    static void      VcpuThreadsStop();
    static VMState   RunSliceThreads(uint32_t* sleep_ms);
    static void      HostTick();
    static void      WriteBitmaps();
    static bool      yield_req;
    static void SwitchVcpu(int k);
    static void SetupAPs();
    static void StartAP(int k, uint8_t vector);
    static void BuildMpTable(int n);
    // acpi rsdp + rsdt + madt (n local apics) in the bios area for a guest that
    // finds its cpus through acpi (a kurono guest: SMP::Init).
    static void BuildAcpiMadt(int n);
    static VMState RunSliceSmp(uint32_t budget_us, bool* idle);
    static VMState RunSlicePar(uint32_t budget_us, bool* idle);
    static void ParSetCtx(int k);
    static void ParStart();
    static void ParStop();
    static uint32_t  host_sleep_ms;
    static const char* why_not;
    static int       force_why;
    static bool      reboot_requested;
    static void*     owner_proc;
    static bool      alpine_booted;
    static char      alpine_boot_log[8192];
    static int       alpine_boot_log_len;
    static bool      debian_booted;
    static char      debian_boot_log[8192];
    static int       debian_boot_log_len;
    static bool      linux_guest_enabled;
    static bool      mb2_mode;        // next first entry is a multiboot2 one
    static bool      i8042_on;        // the virtual 8042 answers ports 0x60/0x64
    static uint32_t  mb2_entry, mb2_info;
    static LinuxGuestProfile linux_guest_profile;

    static bool SetupIOBitmap();
    static bool SetupMSRBitmap();
    static bool SetupEPT();
    static bool SetupDevices();
    static bool SetupVMCSForLinux();
    static bool SetupVMCBForLinux();

    static VMState ProcessVMExit();
    static void    TickDevices();

    static void ConfigureGuestProtectedMode(uint32_t entry_point,
                                             uint32_t boot_params_addr);
};
