//  kurono os - virtual machine monitor implementation
//  intel vt-x / amd-v detection, vmcs/vmcb setup, vmx lifecycle
#include "vmm.h"
#include "hypervisor.h"   // boot flags
#include "hvcalls.h"      // under kurono.hyper=1
#include "../kernel/kimage.h"   // heap direct-map pointers -> phys
#include "../drivers/serial.h"
#include "../kernel/heap.h"
#include "../proc/smp.h"

// g_vmx_guest_regs points at the current vcpu's saved gprs for the exit handler; it must
// have C linkage and external scope so the asm can reference it. the guest x87/sse state is also
// saved: entry fxrstors it before vmresume and fxsaves it after exit, around the host image.
extern "C" { alignas(16) uint8_t g_vmx_guest_fx[512]; }     // power-on image: the template each vcpu copies
void VMM::ResetGuestFPU() {
    for (int i = 0; i < 512; i++) g_vmx_guest_fx[i] = 0;
    *(uint16_t*)(g_vmx_guest_fx + 0) = 0x037F;      // fcw: all exceptions masked
    *(uint32_t*)(g_vmx_guest_fx + 24) = 0x1F80;     // mxcsr power-on value
    *(uint32_t*)(g_vmx_guest_fx + 28) = 0x0000FFFF; // mxcsr_mask
}

// same for amd svm - must be extern "c" for movabs in inline asm
extern "C" { uint64_t* volatile g_svm_guest_regs = nullptr; }

// vm-exit return stub - kept for amd-v and as a fallback.
// intel vt-x now uses an inline asm label for host_rip instead.
extern "C" void _vmm_host_return_stub() {
    // legacy stub - amd svm path still references this symbol.
}

// helper: allocate page-aligned memory from kernel heap
static void* AllocAligned(size_t size, size_t align) {
    // allocate extra for alignment + pointer storage
    void* raw = KernelHeap::Alloc(size + align + sizeof(void*));
    if (!raw) return nullptr;
    uintptr_t addr = (uintptr_t)raw + sizeof(void*);
    uintptr_t aligned = (addr + align - 1) & ~(align - 1);
    // store original pointer just before the aligned address for freeing
    ((void**)aligned)[-1] = raw;
    return (void*)aligned;
}

static void FreeAligned(void* aligned) {
    if (!aligned) return;
    void* raw = ((void**)aligned)[-1];
    KernelHeap::Free(raw);
}

VirtType VMM::virt_type       = VIRT_NONE;
bool     VMM::initialized     = false;
bool     VMM::vmx_on          = false;
// vmx root mode is per logical processor: every cpu that runs a vcpu does its own vmxon
static bool g_vmx_cpu[SMP_MAX_CPUS];
static vCPU* g_cur_vcpu[SMP_MAX_CPUS];             // the vcpu last entered on each cpu
static inline uint32_t vcpu_cpu() { uint32_t i = SMP::CpuIndex(); return i < SMP_MAX_CPUS ? i : 0; }
static inline bool vmx_here() { return HvCalls::On() || g_vmx_cpu[vcpu_cpu()]; }
static inline void vmx_set(bool on) { g_vmx_cpu[vcpu_cpu()] = on; }
vCPU* VMM::Current() { return g_cur_vcpu[vcpu_cpu()]; }
void VMM::SetCurrent(vCPU* c) { g_cur_vcpu[vcpu_cpu()] = c; }
bool     VMM::svm_enabled     = false;
bool     VMM::nested          = false;
bool     VMM::whpx_detected   = false;
bool     VMM::whpx_nested_ok  = false;
uint32_t VMM::max_hv_leaf     = 0;
int      VMM::vcpu_count      = 0;
uint32_t VMM::vmx_revision_id = 0;
uint32_t VMM::last_vm_instr_error = 0;
uint64_t VMM::last_vm_entry_guest_rip = 0;
uint64_t VMM::last_vm_entry_guest_cr0 = 0;
uint64_t VMM::last_vm_entry_guest_cr4 = 0;
char     VMM::vendor_string[16] = {0};
char     VMM::hv_vendor_string[16] = {0};

//  low-level cpu intrinsics - inline asm for x86_64

static inline void cpuid(uint32_t leaf, uint32_t& eax, uint32_t& ebx,
                          uint32_t& ecx, uint32_t& edx) {
    asm volatile("cpuid"
        : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
        : "a"(leaf), "c"(0));
}

struct PackedDescriptorTablePtr {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

static uint64_t ReadFSBase() {
    return VMM::ReadMSR(0xC0000100);
}

static uint64_t ReadGSBase() {
    return VMM::ReadMSR(0xC0000101);
}

static uint64_t ReadTRBase(uint16_t tr_selector) {
    if ((tr_selector & 0xFFF8) == 0) return 0;

    PackedDescriptorTablePtr gdtr;
    asm volatile("sgdt %0" : "=m"(gdtr));

    uint16_t index = (uint16_t)(tr_selector & 0xFFF8);
    if ((uint32_t)index + 15 > gdtr.limit) return 0;

    uint8_t* desc = (uint8_t*)(uintptr_t)(gdtr.base + index);
    uint64_t base = 0;
    base |= ((uint64_t)desc[2]);
    base |= ((uint64_t)desc[3]) << 8;
    base |= ((uint64_t)desc[4]) << 16;
    base |= ((uint64_t)desc[7]) << 24;
    base |= ((uint64_t)desc[8]) << 32;
    base |= ((uint64_t)desc[9]) << 40;
    base |= ((uint64_t)desc[10]) << 48;
    base |= ((uint64_t)desc[11]) << 56;
    return base;
}

uint64_t VMM::ReadMSR(uint32_t msr) {
    if (HvCalls::On() && msr >= 0x480 && msr <= 0x490) return HvCalls::Cap(msr);
    uint32_t lo, hi;
    asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}

void VMM::WriteMSR(uint32_t msr, uint64_t value) {
    uint32_t lo = (uint32_t)(value & 0xFFFFFFFF);
    uint32_t hi = (uint32_t)(value >> 32);
    asm volatile("wrmsr" : : "c"(msr), "a"(lo), "d"(hi));
}

uint64_t VMM::ReadCR0() {
    uint64_t v;
    asm volatile("mov %%cr0, %0" : "=r"(v));
    return v;
}

static inline void write_cr0(uint64_t val) {
    asm volatile("mov %0, %%cr0" : : "r"(val));
}

uint64_t VMM::ReadCR3() {
    uint64_t v;
    asm volatile("mov %%cr3, %0" : "=r"(v));
    return v;
}

uint64_t VMM::ReadCR4() {
    uint64_t v;
    asm volatile("mov %%cr4, %0" : "=r"(v));
    return v;
}

void VMM::WriteCR4(uint64_t val) {
    asm volatile("mov %0, %%cr4" : : "r"(val));
}

//  initialization & detection

// safe msr read. returns false when the msr cannot be read (a general protection fault). under whpx
// some amd msrs are not emulated on intel hosts, and a plain rdmsr would triple-fault the guest. this
// is only used during init. under a hypervisor the cpuid leaves answer the question instead, so no
// unsafe msr is read. outside a hypervisor the msrs are real and safe to read.

bool VMM::SafeReadMSR(uint32_t msr, uint64_t& out) {
    // under whpx, only read msrs we know are emulated
    if (whpx_detected) {
        // hyper-v emulates the standard intel msrs. the amd msrs (0xc000xxxx) are not emulated
        // on intel whpx hosts, and reading one raises a general protection fault, which crashes
        // the guest.
        if (msr >= 0xC0000000 && msr != 0xC0000080) {
            // 0xc0000080 = ia32_efer - universally emulated
            // all other 0xcxxxxxxx msrs (vm_cr, vm_hsave_pa, etc.) are
            // amd-specific and unsafe under whpx on intel hosts.
            SerialLogger::Log("VMM: Skipping unsafe AMD MSR 0x");
            SerialLogger::LogHex(msr);
            SerialLogger::Log(" under WHPX\r\n");
            out = 0;
            return false;
        }
    }
    out = ReadMSR(msr);
    return true;
}

void VMM::DetectHypervisor() {
    uint32_t eax, ebx, ecx, edx;

    // cpuid leaf 0x40000000 - hypervisor vendor string
    cpuid(0x40000000, eax, ebx, ecx, edx);

    // eax = max hypervisor leaf supported
    max_hv_leaf = eax;
    // ebx:ecx:edx = vendor string (12 chars)
    *(uint32_t*)&hv_vendor_string[0] = ebx;
    *(uint32_t*)&hv_vendor_string[4] = ecx;
    *(uint32_t*)&hv_vendor_string[8] = edx;
    hv_vendor_string[12] = 0;

    bool hv_leaf_valid = (max_hv_leaf >= 0x40000001 && max_hv_leaf <= 0x400000FF);
    bool hv_vendor_present = (ebx | ecx | edx) != 0;

    if (!hv_leaf_valid || !hv_vendor_present) {
        nested = false;
        whpx_detected = false;
        whpx_nested_ok = false;
        max_hv_leaf = 0;
        hv_vendor_string[0] = 0;
        SerialLogger::Log("VMM: Hypervisor CPUID hint was not backed by valid hypervisor leaves; treating system as bare metal\r\n");
        return;
    }

    nested = true;

    SerialLogger::Log("VMM: Hypervisor vendor: '");
    SerialLogger::Log(hv_vendor_string);
    SerialLogger::Log("' (max leaf 0x");
    SerialLogger::LogHex(max_hv_leaf);
    SerialLogger::Log(")\r\n");

    // hex dump vendor bytes for debugging (sometimes they're non-printable)
    SerialLogger::Log("VMM: HV CPUID 0x40000000: EBX=0x");
    SerialLogger::LogHex(ebx);
    SerialLogger::Log(" ECX=0x");
    SerialLogger::LogHex(ecx);
    SerialLogger::Log(" EDX=0x");
    SerialLogger::LogHex(edx);
    SerialLogger::Log("\r\n");

    // detection methods, in priority order:
    // 1. the vendor string starts with "micr" (standard hyper-v).
    // 2. the vendor string is blank or garbled but max_hv_leaf >= 0x40000006. only hyper-v
    //    reports that many leaves, and qemu under whpx may not pass the vendor string through
    //    correctly.
    // 3. the kvm max leaf is typically 0x40000001, and tcg has no hv leaves.

    bool vendor_is_msft = (hv_vendor_string[0] == 'M' && hv_vendor_string[1] == 'i' &&
                           hv_vendor_string[2] == 'c' && hv_vendor_string[3] == 'r');
    bool high_hv_leaves = (max_hv_leaf >= 0x40000006);

    if (vendor_is_msft || high_hv_leaves) {
        whpx_detected = true;
        whpx_nested_ok = false;
        if (vendor_is_msft) {
            SerialLogger::Log("VMM: Microsoft Hyper-V / WHPX detected (vendor string)\r\n");
        } else {
            SerialLogger::Log("VMM: Hyper-V / WHPX detected (max leaf 0x");
            SerialLogger::LogHex(max_hv_leaf);
            SerialLogger::Log(" implies Hyper-V)\r\n");
        }

        // hyper-v cpuid leaf 0x4000000a holds the nested features. nested virt can only be used when
        // that leaf is present and eax is not 0. qemu's whpx does not implement nested svm or vmx, and
        // its leaf may hold zeros, so only real hyper-v vms with -exposevirtualizationextensions $true
        // get it. without it, vmrun and vmlaunch crash the vm.

        if (max_hv_leaf >= 0x4000000A) {
            cpuid(0x4000000A, eax, ebx, ecx, edx);
            SerialLogger::Log("VMM: HV nested features (0x4000000A): EAX=0x");
            SerialLogger::LogHex(eax);
            SerialLogger::Log(" EBX=0x");
            SerialLogger::LogHex(ebx);
            SerialLogger::Log("\r\n");

            // hyper-v nested features leaf:
            //   eax bit 0 = direct virtual flush (enlightened tlb)
            //   eax bit 2 = enlightened msr bitmap
            //   eax bit 3 = page fault handling
            //   eax bit 18 = enlightened vmcs version (nested vmx when non-zero)
            // any non-zero bit means the l0 hypervisor supports nested virt.
            if (eax != 0) {
                whpx_nested_ok = true;
                SerialLogger::Log("VMM: WHPX NESTED VIRT SUPPORTED - vmrun/vmlaunch safe\r\n");
            } else {
                SerialLogger::Log("VMM: Nested leaf present but EAX=0 - nested NOT supported\r\n");
                SerialLogger::Log("VMM: vmrun/vmlaunch would hang or crash the VM\r\n");
            }
        } else {
            SerialLogger::Log("VMM: Max HV leaf 0x");
            SerialLogger::LogHex(max_hv_leaf);
            SerialLogger::Log(" < 0x4000000A - NO nested virt\r\n");
            SerialLogger::Log("VMM: vmrun/vmlaunch would crash the VM (VP exit code 4)\r\n");
        }

        // also log partition features for diagnostics
        if (max_hv_leaf >= 0x40000003) {
            cpuid(0x40000003, eax, ebx, ecx, edx);
            SerialLogger::Log("VMM: HV partition features (0x40000003): EAX=0x");
            SerialLogger::LogHex(eax);
            SerialLogger::Log(" EDX=0x");
            SerialLogger::LogHex(edx);
            SerialLogger::Log("\r\n");
        }
    }
    // check for kvmkvmkvm (kvm), tcgtcgtcgtcg (tcg/qemu emulated)
    else if (hv_vendor_string[0] == 'K' && hv_vendor_string[1] == 'V' &&
             hv_vendor_string[2] == 'M') {
        SerialLogger::Log("VMM: KVM hypervisor detected\r\n");
    }
    else if (hv_vendor_string[0] == 'T' && hv_vendor_string[1] == 'C' &&
             hv_vendor_string[2] == 'G') {
        SerialLogger::Log("VMM: QEMU/TCG (software) detected\r\n");
    }
}

bool VMM::DetectWHPXNestedVirt() {
    if (!whpx_detected) return false;

    // under whpx, check what nested virt the host actually supports.
    // hyper-v leaf 0x40000003 edx bit 4 = nested virt available.
    uint32_t eax, ebx, ecx, edx;
    cpuid(0x40000003, eax, ebx, ecx, edx);

    bool nested_supported = (edx & (1 << 4)) != 0;

    // even if the hyper-v feature flag is not set, qemu+whpx may still
    // expose vt-x/svm via cpuid.  the real test is whether the enable
    // operation (vmxon / efer.svme) succeeds at runtime.  we return
    // true here if cpuid says either vt-x or svm is available; the
    // actual enable will be attempted later with fallback.
    if (!nested_supported) {
        // fall back to checking cpuid directly
        if (DetectVTx() || DetectSVM()) {
            SerialLogger::Log("VMM: WHPX nested flag absent but CPUID shows virt bits\r\n");
            return true;
        }
    }
    return nested_supported;
}

void VMM::Init() {
    if (initialized) return;
    initialized = true;
    vcpu_count = 0;
    for (int i = 0; i < SMP_MAX_CPUS; i++) { g_vmx_cpu[i] = false; g_cur_vcpu[i] = nullptr; }
    svm_enabled = false;
    nested = false;
    whpx_detected = false;
    whpx_nested_ok = false;
    max_hv_leaf = 0;
    last_vm_instr_error = 0;
    last_vm_entry_guest_rip = 0;
    last_vm_entry_guest_cr0 = 0;
    last_vm_entry_guest_cr4 = 0;
    hv_vendor_string[0] = 0;

    SerialLogger::Log("VMM: Initializing...\r\n");

    // get cpu vendor string
    uint32_t eax, ebx, ecx, edx;
    cpuid(0, eax, ebx, ecx, edx);
    *(uint32_t*)&vendor_string[0] = ebx;
    *(uint32_t*)&vendor_string[4] = edx;
    *(uint32_t*)&vendor_string[8] = ecx;
    vendor_string[12] = 0;

    SerialLogger::Log("VMM: CPU Vendor: ");
    SerialLogger::Log(vendor_string);
    SerialLogger::Log("\r\n");

    // check for hypervisor presence (cpuid.1.ecx bit 31)
    cpuid(1, eax, ebx, ecx, edx);
    if (ecx & CPUID_HYPERVISOR_BIT) {
        SerialLogger::Log("VMM: Hypervisor CPUID bit set - probing hypervisor leaves\r\n");
        DetectHypervisor();
        if (nested) {
            SerialLogger::Log("VMM: Running under a hypervisor (nested virt)\r\n");
        }
    }

    // strategy:
    //   1. check vt-x cpuid bit (works on intel real hw and hyper-v intel hosts)
    //   2. check svm cpuid bit (works on amd real hw and qemu +svm)
    //   3. under whpx: be careful with msr reads - intel msrs only on intel,
    //      amd msrs only on amd.  whpx on intel host + qemu -cpu qemu64,+svm
    //      will expose svm cpuid bit but amd msrs are not emulated.
    //
    // we try vt-x first (preferred under whpx on intel hosts), then svm.

    bool vtx_cpuid = DetectVTx();
    bool svm_cpuid = DetectSVM();

    SerialLogger::Log("VMM: CPUID - VT-x: ");
    SerialLogger::Log(vtx_cpuid ? "YES" : "no");
    SerialLogger::Log(", SVM: ");
    SerialLogger::Log(svm_cpuid ? "YES" : "no");
    SerialLogger::Log("\r\n");

    if (vtx_cpuid) {
        // intel vt-x path
        SerialLogger::Log("VMM: Intel VT-x detected via CPUID\r\n");

        uint64_t feature_control = 0;
        bool fc_ok = SafeReadMSR(MSR_IA32_FEATURE_CONTROL, feature_control);
        bool vtx_usable = false;

        if (fc_ok) {
            SerialLogger::Log("VMM: IA32_FEATURE_CONTROL = 0x");
            SerialLogger::LogHex((uint32_t)feature_control);
            SerialLogger::Log("\r\n");

            if (!(feature_control & FEATURE_CONTROL_LOCKED)) {
                // unlocked - we can enable vt-x ourselves (bare metal)
                SerialLogger::Log("VMM: Feature control unlocked - will lock with VMXON enabled\r\n");
                vtx_usable = true;
            } else if (feature_control & FEATURE_CONTROL_VMXON) {
                // locked with vmxon enabled - bios enabled vt-x for us
                SerialLogger::Log("VMM: VT-x enabled in BIOS/firmware\r\n");
                vtx_usable = true;
            } else {
                // locked with vmxon disabled - bios intentionally blocked vt-x
                SerialLogger::Log("VMM: VT-x LOCKED OUT by firmware (VMXON bit clear)\r\n");
                if (whpx_detected) {
                    // under whpx, l0 manages vmx - vmxon bit in guest msr is irrelevant
                    SerialLogger::Log("VMM: WHPX manages VMX - proceeding anyway\r\n");
                    vtx_usable = true;
                } else {
                    SerialLogger::Log("VMM: Enable Intel Virtualization Technology in BIOS\r\n");
                }
            }
        } else {
            // can't read the msr - assume vt-x is available (best-effort)
            SerialLogger::Log("VMM: Cannot read IA32_FEATURE_CONTROL - assuming VT-x available\r\n");
            vtx_usable = true;
        }

        if (vtx_usable) {
            virt_type = VIRT_INTEL_VTX;
            uint64_t vmx_basic = 0;
            if (SafeReadMSR(MSR_IA32_VMX_BASIC, vmx_basic)) {
                vmx_revision_id = (uint32_t)(vmx_basic & 0x7FFFFFFF);
                SerialLogger::Log("VMM: VMX Revision ID: 0x");
                SerialLogger::LogHex(vmx_revision_id);
                SerialLogger::Log("\r\n");
            }
            SerialLogger::Log("VMM: Intel VT-x ready\r\n");
        } else {
            virt_type = VIRT_NONE;
            SerialLogger::Log("VMM: VT-x detected but not usable\r\n");
        }
    } else if (svm_cpuid) {
        // amd svm path
        SerialLogger::Log("VMM: AMD-V (SVM) bit present in CPUID\r\n");

        // under whpx, qemu -cpu qemu64,+svm shows svm in cpuid, but:
        // 1. the amd msrs (vm_cr, vm_hsave_pa) may not be emulated, and touching them raises a
        //    general protection fault.
        // 2. even when efer.svme writes succeed, vmrun causes a vp exit with code 4 unless the
        //    host hyper-v supports nested virt (leaf 0x4000000a). qemu's whpx does not.
        // svm is reported as present, but it is only marked usable when hyper-v cpuid confirms
        // nested virt.
        if (whpx_detected) {
            SerialLogger::Log("VMM: WHPX + SVM - skipping VM_CR MSR check\r\n");
            if (whpx_nested_ok) {
                SerialLogger::Log("VMM: WHPX nested virt CONFIRMED - SVM usable\r\n");
                virt_type = VIRT_AMD_SVM;
            } else {
                SerialLogger::Log("VMM: WHPX nested virt NOT supported by host\r\n");
                SerialLogger::Log("VMM: SVM detected in CPUID but vmrun would crash\r\n");
                SerialLogger::Log("VMM: Marking HW virt as unavailable to avoid VP exit code 4\r\n");
                virt_type = VIRT_NONE;
            }
        } else {
            // bare metal or kvm - safe to read amd msrs
            uint64_t vm_cr = 0;
            if (SafeReadMSR(MSR_VM_CR, vm_cr)) {
                if ((vm_cr & (1 << 4)) == 0) {
                    SerialLogger::Log("VMM: SVM enabled (VM_CR.SVMDIS=0)\r\n");
                    virt_type = VIRT_AMD_SVM;
                } else {
                    SerialLogger::Log("VMM: SVM disabled in BIOS (VM_CR.SVMDIS=1)\r\n");
                }
            } else {
                SerialLogger::Log("VMM: Cannot read VM_CR - assuming SVM available\r\n");
                virt_type = VIRT_AMD_SVM;
            }
        }

        if (virt_type == VIRT_AMD_SVM) {
            SerialLogger::Log("VMM: AMD-V (SVM) activated\r\n");
        }
    } else {
        virt_type = VIRT_NONE;
        SerialLogger::Log("VMM: No hardware virtualization support detected\r\n");

        // under whpx, try one more thing: hyper-v may not set the standard
        // cpuid bits but still support nested virt via enlightenments.
        if (whpx_detected && DetectWHPXNestedVirt()) {
            SerialLogger::Log("VMM: WHPX nested virt available via enlightenments\r\n");
            // hyper-v on intel: use vt-x as the interface.
            virt_type = VIRT_INTEL_VTX;
        }
    }

    if (HvCalls::Init()) virt_type = VIRT_INTEL_VTX;     // cpuid hides vt-x from kurono, its guests run all the same

    SerialLogger::Log("VMM: Initialization complete - type=");
    SerialLogger::Log(virt_type == VIRT_INTEL_VTX ? "VT-x" :
                      virt_type == VIRT_AMD_SVM   ? "SVM"  : "NONE");
    if (whpx_detected) SerialLogger::Log(" [WHPX]");
    if (nested) SerialLogger::Log(" [nested]");
    SerialLogger::Log("\r\n");
}

bool VMM::IsSupported() { return virt_type != VIRT_NONE; }

static bool g_allow_svm = false;   // kurono.vm.svm=1
void VMM::AllowSVM(bool on) { g_allow_svm = on; }
bool VMM::GuestsAllowed() { return virt_type == VIRT_INTEL_VTX || (virt_type == VIRT_AMD_SVM && g_allow_svm); }
bool VMM::IsNested() { return nested; }
uint32_t VMM::GetLastVMInstructionError() { return last_vm_instr_error; }
uint64_t VMM::GetLastVMEntryGuestRip() { return last_vm_entry_guest_rip; }

// vmx does not switch these msrs on entry and exit: efer, pat, debugctl, sysenter, fs/gs base,
// tsc_aux on a cpu with rdtscp. swap them by hand around vmlaunch and vmresume. tsc_aux matters
// because each guest ap reads it as its cpu index.
static const uint32_t g_switched_msr_ids[6] = {
    0xC0000102, 0xC0000081, 0xC0000082, 0xC0000083, 0xC0000084, 0xC0000103
};
static uint64_t g_guest_switched_dummy[6] = { 0, 0, 0, 0, 0, 0 };   // before any vcpu ran
static int sw_msr_count() {
    static int n = 0;
    if (!n) {
        uint32_t a, b, c, d;
        asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000000u), "c"(0));
        n = 5;
        if (a >= 0x80000001u) {
            asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000001u), "c"(0));
            if (d & (1u << 27)) n = 6;
        }
    }
    return n;
}

uint64_t* VMM::GuestSwitchedMSR(uint32_t msr) {
    for (int i = 0; i < sw_msr_count(); i++) {
        if (g_switched_msr_ids[i] == msr) { vCPU* c = Current(); return c ? &c->sw_msr[i] : &g_guest_switched_dummy[i]; }
    }
    return nullptr;
}

static void LogCtl(const char* name, uint32_t field, uint32_t msr) {
    uint64_t allowed = 0;
    VMM::SafeReadMSR(msr, allowed);
    uint32_t val = (uint32_t)VMM::VMRead(field);
    uint32_t a0 = (uint32_t)allowed, a1 = (uint32_t)(allowed >> 32);
    SerialLogger::Log("VMM:   ");
    SerialLogger::Log(name);
    SerialLogger::Log("=0x");
    SerialLogger::LogHex(val);
    SerialLogger::Log(" allowed0=0x");
    SerialLogger::LogHex(a0);
    SerialLogger::Log(" allowed1=0x");
    SerialLogger::LogHex(a1);
    if ((val & a0) != a0 || (val & ~a1) != 0) SerialLogger::Log(" <-- VIOLATES");
    SerialLogger::Log("\r\n");
}

// dump every control the sdm 26.2.1 checks so an error 7 names its field
void VMM::DumpVMXControlDiag() {
    uint64_t basic = 0;
    SafeReadMSR(MSR_IA32_VMX_BASIC, basic);
    bool tru = (basic >> 55) & 1;
    LogCtl("pin", VMCS_PIN_BASED_CONTROLS, tru ? MSR_IA32_VMX_TRUE_PINBASED : MSR_IA32_VMX_PINBASED_CTLS);
    LogCtl("proc", VMCS_PROC_BASED_CONTROLS, tru ? MSR_IA32_VMX_TRUE_PROCBASED : MSR_IA32_VMX_PROCBASED_CTLS);
    LogCtl("proc2", VMCS_PROC_BASED_CONTROLS2, MSR_IA32_VMX_PROCBASED_CTLS2);
    LogCtl("exit", VMCS_EXIT_CONTROLS, tru ? MSR_IA32_VMX_TRUE_EXIT : MSR_IA32_VMX_EXIT_CTLS);
    LogCtl("entry", VMCS_ENTRY_CONTROLS, tru ? MSR_IA32_VMX_TRUE_ENTRY : MSR_IA32_VMX_ENTRY_CTLS);
    uint64_t cap = 0;
    SafeReadMSR(MSR_IA32_VMX_EPT_VPID_CAP, cap);
    SerialLogger::Log("VMM:   eptp=0x");
    SerialLogger::LogHex(VMRead(VMCS_EPT_POINTER));
    SerialLogger::Log(" ept_cap=0x");
    SerialLogger::LogHex(cap);
    SerialLogger::Log(" msr_bitmap=0x");
    SerialLogger::LogHex(VMRead(VMCS_MSR_BITMAP_ADDR));
    SerialLogger::Log(" io_a=0x");
    SerialLogger::LogHex(VMRead(VMCS_IO_BITMAP_A));
    SerialLogger::Log(" link=0x");
    SerialLogger::LogHex(VMRead(VMCS_VMCS_LINK_PTR));
    SerialLogger::Log("\r\n");
}
uint64_t VMM::GetLastVMEntryGuestCr0() { return last_vm_entry_guest_cr0; }
uint64_t VMM::GetLastVMEntryGuestCr4() { return last_vm_entry_guest_cr4; }
bool VMM::IsWHPX() { return whpx_detected; }
bool VMM::IsWHPXNestedOk() { return whpx_nested_ok; }
const char* VMM::GetHypervisorVendor() { return hv_vendor_string; }
VirtType VMM::GetType() { return virt_type; }
const char* VMM::GetVendor() { return vendor_string; }

//  feature detection

bool VMM::DetectVTx() {
    uint32_t eax, ebx, ecx, edx;
    cpuid(1, eax, ebx, ecx, edx);
    return (ecx & CPUID_VMX_BIT) != 0;
}

bool VMM::DetectSVM() {
    uint32_t eax, ebx, ecx, edx;
    // check amd extended features
    cpuid(0x80000001, eax, ebx, ecx, edx);
    return (ecx & CPUID_SVM_BIT) != 0;
}

bool VMM::IsVTxEnabled() {
    if (!DetectVTx()) return false;
    uint64_t feature_control = 0;
    if (!SafeReadMSR(MSR_IA32_FEATURE_CONTROL, feature_control)) {
        // cannot read the msr; under whpx this is expected - assume available
        return whpx_detected;
    }
    // must be locked and vmxon enabled outside smx
    if (!(feature_control & FEATURE_CONTROL_LOCKED)) {
        // not locked - we could enable it by writing the msr
        return true;  // potentially available
    }
    return (feature_control & FEATURE_CONTROL_VMXON) != 0;
}

bool VMM::IsSVMEnabled() {
    if (!DetectSVM()) return false;
    // under whpx, amd msrs may not be emulated - skip the check
    if (whpx_detected) return true;
    uint64_t vm_cr = 0;
    if (!SafeReadMSR(MSR_VM_CR, vm_cr)) return true; // assume available
    // bit 4 = svmdis (svm disabled when set)
    return (vm_cr & (1 << 4)) == 0;
}

uint32_t VMM::GetVMXRevisionId() { return vmx_revision_id; }

//  intel vmx operations

bool VMM::VMXOn() {
    if (virt_type != VIRT_INTEL_VTX) return false;
    if (vmx_here()) return true;

    SerialLogger::Log("VMM: Entering VMX root mode...");
    if (nested) SerialLogger::Log(" (nested)");
    SerialLogger::Log("\r\n");

    uint64_t old_cr0 = ReadCR0();
    uint64_t old_cr4 = ReadCR4();

    // ensure cr0/cr4 satisfy intel's vmx fixed-bit requirements.
    // if these are wrong, vmxon raises #gp on real hardware.
    uint64_t cr0_fixed0 = 0, cr0_fixed1 = ~0ull;
    uint64_t cr4_fixed0 = 0, cr4_fixed1 = ~0ull;
    if (!SafeReadMSR(MSR_IA32_VMX_CR0_FIXED0, cr0_fixed0) ||
        !SafeReadMSR(MSR_IA32_VMX_CR0_FIXED1, cr0_fixed1) ||
        !SafeReadMSR(MSR_IA32_VMX_CR4_FIXED0, cr4_fixed0) ||
        !SafeReadMSR(MSR_IA32_VMX_CR4_FIXED1, cr4_fixed1)) {
        SerialLogger::Log("VMM: Cannot read VMX fixed-bit MSRs\r\n");
        return false;
    }

    uint64_t cr0 = old_cr0;
    uint64_t cr4 = old_cr4;
    cr0 |= cr0_fixed0;
    cr0 &= cr0_fixed1;
    cr4 |= cr4_fixed0;
    cr4 &= cr4_fixed1;
    cr4 |= CR4_VMXE;
    write_cr0(cr0);
    WriteCR4(cr4);

    // ensure feature control msr allows vmxon.
    uint64_t fc = 0;
    if (!SafeReadMSR(MSR_IA32_FEATURE_CONTROL, fc)) {
        SerialLogger::Log("VMM: Cannot read IA32_FEATURE_CONTROL\r\n");
        WriteCR4(old_cr4);
        write_cr0(old_cr0);
        return false;
    }
    if (!(fc & FEATURE_CONTROL_LOCKED)) {
        fc |= FEATURE_CONTROL_LOCKED | FEATURE_CONTROL_VMXON;
        WriteMSR(MSR_IA32_FEATURE_CONTROL, fc);
    } else if ((fc & FEATURE_CONTROL_VMXON) == 0) {
        SerialLogger::Log("VMM: VMXON blocked by firmware\r\n");
        WriteCR4(old_cr4);
        write_cr0(old_cr0);
        return false;
    }

    // allocate vmxon region (4kb aligned)
    VMCSRegion* vmxon_region = (VMCSRegion*)AllocAligned(4096, 4096);
    if (!vmxon_region) {
        SerialLogger::Log("VMM: Failed to allocate VMXON region\r\n");
        WriteCR4(old_cr4);
        write_cr0(old_cr0);
        return false;
    }

    // clear and set revision id
    for (int i = 0; i < 4096; i++) ((uint8_t*)vmxon_region)[i] = 0;
    vmxon_region->revision_id = vmx_revision_id;

    // vmxon instruction
    uint64_t phys_addr = KernelPhysOf(vmxon_region);
    uint8_t  error = 0;
    asm volatile(
        "vmxon %[addr]\n\t"
        "setna %[err]"
        : [err] "=rm"(error)
        : [addr] "m"(phys_addr)
        : "cc", "memory"
    );

    if (error) {
        SerialLogger::Log("VMM: VMXON failed\r\n");
        FreeAligned(vmxon_region);
        WriteCR4(old_cr4);
        write_cr0(old_cr0);
        return false;
    }

    vmx_set(true);
    SerialLogger::Log("VMM: VMX root mode active\r\n");
    return true;
}

uint32_t VMM::CpusIn() { uint32_t n = 0; for (bool b : g_vmx_cpu) n += b; return n; }
void VMM::VMXOff() {
    if (!vmx_here()) return;
    asm volatile("vmxoff" ::: "cc");
    vmx_set(false);

    // clear vmxe in cr4
    uint32_t cr4 = ReadCR4();
    cr4 &= ~CR4_VMXE;
    WriteCR4(cr4);

    SerialLogger::Log("VMM: VMX root mode deactivated\r\n");
}

bool VMM::VMClear(VMCSRegion* region) {
    if (!vmx_here() || !region) return false;
    if (HvCalls::On()) return HvCalls::Put(region);
    uint64_t phys = KernelPhysOf(region);
    uint8_t error = 0;
    asm volatile(
        "vmclear %[addr]\n\t"
        "setna %[err]"
        : [err] "=rm"(error)
        : [addr] "m"(phys)
        : "cc", "memory"
    );
    return !error;
}

bool VMM::VMPtrLoad(VMCSRegion* region) {
    if (!vmx_here() || !region) return false;
    if (HvCalls::On()) { HvCalls::Current(region); return true; }
    uint64_t phys = KernelPhysOf(region);
    uint8_t error = 0;
    asm volatile(
        "vmptrld %[addr]\n\t"
        "setna %[err]"
        : [err] "=rm"(error)
        : [addr] "m"(phys)
        : "cc", "memory"
    );
    return !error;
}

void VMM::VMWrite(uint32_t field, uint64_t value) {
    if (HvCalls::On()) { HvCalls::Write(field, value); return; }
    if (virt_type != VIRT_INTEL_VTX || !vmx_here()) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            SerialLogger::Log("VMM: VMWrite skipped - VMX not active\r\n");
        }
        (void)field;
        (void)value;
        return;
    }
    uint64_t f64 = field;  // vmwrite requires natural-width operands in 64-bit mode
    asm volatile("vmwrite %1, %0" : : "r"(f64), "rm"(value) : "cc");
}

uint64_t VMM::VMRead(uint32_t field, bool* ok) {
    if (ok) *ok = true;
    if (HvCalls::On()) { uint64_t v = 0; const bool r = HvCalls::Read(field, &v); if (ok) *ok = r; return v; }
    if (virt_type != VIRT_INTEL_VTX || !vmx_here()) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            SerialLogger::Log("VMM: VMRead skipped - VMX not active\r\n");
        }
        (void)field;
        if (ok) *ok = false;
        return 0;
    }
    uint64_t value = 0;
    uint64_t f64 = field;  // vmread requires natural-width operands in 64-bit mode
    asm volatile("vmread %1, %0" : "=rm"(value) : "r"(f64) : "cc");
    return value;
}

bool VMM::VMLaunch() {
    if (virt_type != VIRT_INTEL_VTX || !vmx_here()) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            SerialLogger::Log("VMM: VMLaunch skipped - VMX not active\r\n");
        }
        return false;
    }
    uint8_t error = 0;
    asm volatile(
        "push %%rbx\n\t"
        "push %%rcx\n\t"
        "push %%rdx\n\t"
        "push %%rsi\n\t"
        "push %%rdi\n\t"
        "push %%rbp\n\t"
        "push %%r8\n\t"
        "push %%r9\n\t"
        "push %%r10\n\t"
        "push %%r11\n\t"
        "push %%r12\n\t"
        "push %%r13\n\t"
        "push %%r14\n\t"
        "push %%r15\n\t"
        "vmlaunch\n\t"
        "setna %[err]\n\t"
        "pop %%r15\n\t"
        "pop %%r14\n\t"
        "pop %%r13\n\t"
        "pop %%r12\n\t"
        "pop %%r11\n\t"
        "pop %%r10\n\t"
        "pop %%r9\n\t"
        "pop %%r8\n\t"
        "pop %%rbp\n\t"
        "pop %%rdi\n\t"
        "pop %%rsi\n\t"
        "pop %%rdx\n\t"
        "pop %%rcx\n\t"
        "pop %%rbx"
        : [err] "=rm"(error)
        :
        : "cc", "memory"
    );
    // if we get here, vmlaunch failed (success = control transferred to guest)
    return !error;
}

bool VMM::VMResume() {
    if (virt_type != VIRT_INTEL_VTX || !vmx_here()) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            SerialLogger::Log("VMM: VMResume skipped - VMX not active\r\n");
        }
        return false;
    }
    uint8_t error = 0;
    asm volatile(
        "push %%rbx\n\t"
        "push %%rcx\n\t"
        "push %%rdx\n\t"
        "push %%rsi\n\t"
        "push %%rdi\n\t"
        "push %%rbp\n\t"
        "push %%r8\n\t"
        "push %%r9\n\t"
        "push %%r10\n\t"
        "push %%r11\n\t"
        "push %%r12\n\t"
        "push %%r13\n\t"
        "push %%r14\n\t"
        "push %%r15\n\t"
        "vmresume\n\t"
        "setna %[err]\n\t"
        "pop %%r15\n\t"
        "pop %%r14\n\t"
        "pop %%r13\n\t"
        "pop %%r12\n\t"
        "pop %%r11\n\t"
        "pop %%r10\n\t"
        "pop %%r9\n\t"
        "pop %%r8\n\t"
        "pop %%rbp\n\t"
        "pop %%rdi\n\t"
        "pop %%rsi\n\t"
        "pop %%rdx\n\t"
        "pop %%rcx\n\t"
        "pop %%rbx"
        : [err] "=rm"(error)
        :
        : "cc", "memory"
    );
    return !error;
}

//  amd svm operations

bool VMM::SVMEnable() {
    if (virt_type != VIRT_AMD_SVM) return false;
    if (svm_enabled) return true;

    SerialLogger::Log("VMM: Enabling SVM...");
    if (nested) SerialLogger::Log(" [NESTED]");
    if (whpx_detected) SerialLogger::Log(" [WHPX]");
    SerialLogger::Log("\r\n");

    // set efer.svme (bit 12)
    uint64_t efer = ReadMSR(0xC0000080); // ia32_efer
    efer |= (1 << 12);
    WriteMSR(0xC0000080, efer);

    // verify the write actually took effect - 
    // some hypervisors silently ignore the svme bit
    uint64_t efer_check = ReadMSR(0xC0000080);
    if (!(efer_check & (1 << 12))) {
        SerialLogger::Log("VMM: EFER.SVME write rejected - SVM not truly available\r\n");

        // under whpx, this means the host doesn't support nested svm
        // (likely an intel host using qemu -cpu qemu64,+svm).
        // the cpuid bit was set by qemu but the hypervisor blocks svme.
        if (whpx_detected) {
            SerialLogger::Log("VMM: WHPX on Intel host - SVM emulated in CPUID only\r\n");
            SerialLogger::Log("VMM: Falling back: will mark HW as unavailable\r\n");
            virt_type = VIRT_NONE;
        }
        return false;
    }

    // allocate host save area (4kb aligned)
    void* hsave = AllocAligned(4096, 4096);
    if (!hsave) {
        SerialLogger::Log("VMM: Failed to allocate host save area\r\n");
        return false;
    }
    for (int i = 0; i < 4096; i++) ((uint8_t*)hsave)[i] = 0;

    // set msr_vm_hsave_pa - under whpx on intel this msr doesn't exist
    if (whpx_detected) {
        // try to write it; if it fails, svm won't work
        // (we can't easily catch #gp, so we just write and hope for the best.
        //  on a real amd host under whpx, this will succeed.)
        SerialLogger::Log("VMM: Writing VM_HSAVE_PA under WHPX - may fault on Intel\r\n");
    }
    WriteMSR(MSR_VM_HSAVE_PA, KernelPhysOf(hsave));

    svm_enabled = true;
    SerialLogger::Log("VMM: SVM enabled, host save area at ");
    SerialLogger::LogHex((uint32_t)(uintptr_t)hsave);
    SerialLogger::Log("\r\n");
    return true;
}

void VMM::SVMDisable() {
    if (!svm_enabled) return;
    uint64_t efer = ReadMSR(0xC0000080);
    efer &= ~(1ULL << 12);
    WriteMSR(0xC0000080, efer);
    svm_enabled = false;
    SerialLogger::Log("VMM: SVM disabled\r\n");
}

void VMM::VMRun(VMCB* vmcb) {
    if (!svm_enabled || !vmcb) return;
    uint64_t phys = KernelPhysOf(vmcb);
    // save all host gprs, load rax with vmcb physical addr, vmrun
    // after #vmexit the guest state is saved to vmcb automatically
    asm volatile(
        "push %%rbp\n\t"
        "push %%rbx\n\t"
        "push %%rcx\n\t"
        "push %%rdx\n\t"
        "push %%rsi\n\t"
        "push %%rdi\n\t"
        "push %%r8\n\t"
        "push %%r9\n\t"
        "push %%r10\n\t"
        "push %%r11\n\t"
        "push %%r12\n\t"
        "push %%r13\n\t"
        "push %%r14\n\t"
        "push %%r15\n\t"
        "mov %0, %%rax\n\t"
        "vmrun\n\t"
        "pop %%r15\n\t"
        "pop %%r14\n\t"
        "pop %%r13\n\t"
        "pop %%r12\n\t"
        "pop %%r11\n\t"
        "pop %%r10\n\t"
        "pop %%r9\n\t"
        "pop %%r8\n\t"
        "pop %%rdi\n\t"
        "pop %%rsi\n\t"
        "pop %%rdx\n\t"
        "pop %%rcx\n\t"
        "pop %%rbx\n\t"
        "pop %%rbp"
        :
        : "r"(phys)
        : "rax", "memory"
    );
}

//  vcpu management

vCPU* VMM::CreateVCPU() {
    vCPU* cpu = (vCPU*)KernelHeap::Alloc(sizeof(vCPU));
    if (!cpu) return nullptr;

    for (unsigned i = 0; i < sizeof(vCPU); i++) ((uint8_t*)cpu)[i] = 0;
    cpu->vcpu_id = vcpu_count++;
    cpu->fx = (uint8_t*)AllocAligned(512, 16);
    if (!cpu->fx) { KernelHeap::Free(cpu); vcpu_count--; return nullptr; }
    for (int i = 0; i < 512; i++) cpu->fx[i] = g_vmx_guest_fx[i];
    for (int i = 0; i < 8; i++) cpu->dr[i] = 0;
    cpu->dr[6] = 0xFFFF0FF0ULL; cpu->dr[7] = 0x400ULL;
    cpu->type = virt_type;
    cpu->launched = false;
    cpu->last_cpu = 0xFFFFFFFFu;
    cpu->cr2 = 0;                  // the heap block is not zeroed

    if (virt_type == VIRT_INTEL_VTX) {
        cpu->vmcs = (VMCSRegion*)AllocAligned(4096, 4096);
        if (!cpu->vmcs) { KernelHeap::Free(cpu); return nullptr; }
        for (int i = 0; i < 4096; i++) ((uint8_t*)cpu->vmcs)[i] = 0;
        cpu->vmcs->revision_id = vmx_revision_id;
        cpu->vmcb = nullptr;
    } else if (virt_type == VIRT_AMD_SVM) {
        cpu->vmcb = (VMCB*)AllocAligned(4096, 4096);
        if (!cpu->vmcb) { KernelHeap::Free(cpu); return nullptr; }
        for (int i = 0; i < 4096; i++) ((uint8_t*)cpu->vmcb)[i] = 0;
        cpu->vmcs = nullptr;
    }

    SerialLogger::Log("VMM: Created vCPU #");
    SerialLogger::LogDec(cpu->vcpu_id);
    SerialLogger::Log("\r\n");
    return cpu;
}

bool VMM::DestroyVCPU(vCPU* cpu) {
    if (!cpu) return true;
    if (cpu->vmcs) {
        if (HvCalls::On()) {
            // the hypervisor owns the real cpu and its state page: keep the memory until it agrees.
            if (!VMClear(cpu->vmcs)) { SerialLogger::Log("VMM: a guest cpu does not come out, memory kept\r\n"); return false; }
            if (!HvCalls::CpuGone(cpu->vmcs)) { SerialLogger::Log("VMM: a guest cpu is still there, memory kept\r\n"); return false; }
        } else if (vmx_here()) VMClear(cpu->vmcs);
        FreeAligned(cpu->vmcs);
    }
    if (cpu->vmcb) FreeAligned(cpu->vmcb);
    if (cpu->fx) FreeAligned(cpu->fx);
    if (cpu->xs) FreeAligned(cpu->xs);
    for (int i = 0; i < SMP_MAX_CPUS; i++) if (g_cur_vcpu[i] == cpu) g_cur_vcpu[i] = nullptr;
    vcpu_count--;
    KernelHeap::Free(cpu);
    return true;
}

bool VMM::SetupVCPU(vCPU* cpu) {
    if (!cpu) return false;

    if (cpu->type == VIRT_INTEL_VTX) {
        if (!vmx_here() && !VMXOn()) return false;
        if (!VMClear(cpu->vmcs)) return false;
        if (!VMPtrLoad(cpu->vmcs)) return false;
        SetupVMCSControls(cpu);
        SetupVMCSHostState(cpu);
        SetupVMCSGuestState(cpu);
        SerialLogger::Log("VMM: Intel VMCS configured for vCPU #");
        SerialLogger::LogDec(cpu->vcpu_id);
        SerialLogger::Log("\r\n");
    } else if (cpu->type == VIRT_AMD_SVM) {
        if (!svm_enabled && !SVMEnable()) return false;
        SetupVMCBControls(cpu);
        SetupVMCBGuestState(cpu);
        SerialLogger::Log("VMM: AMD VMCB configured for vCPU #");
        SerialLogger::LogDec(cpu->vcpu_id);
        SerialLogger::Log("\r\n");
    }
    return true;
}

int VMM::RunVCPU(vCPU* cpu) {
    if (!cpu) return -1;

    last_vm_instr_error = 0;
    last_vm_entry_guest_rip = 0;
    last_vm_entry_guest_cr0 = 0;
    last_vm_entry_guest_cr4 = 0;

    if (cpu->type == VIRT_INTEL_VTX) {
        // load vmcs
        if (!VMPtrLoad(cpu->vmcs)) return -1;
        if (HvCalls::On()) {                // the fpu images as below, everything else is the hypervisor's
            alignas(16) uint8_t own_fx[512];
            uint64_t fl;
            asm volatile("pushfq; popq %0; cli" : "=r"(fl) : : "memory");
            SetCurrent(cpu);
            asm volatile("fxsave64 %0" : "=m"(own_fx) : : "memory");
            const int er = EnterLoaded(cpu);
            asm volatile("fxrstor64 %0" : : "m"(own_fx) : "memory");
            asm volatile("pushq %0; popfq" : : "r"(fl) : "memory", "cc");
            if (!(fl & 0x200) && er == 1) asm volatile("sti; nop; cli" : : : "memory");
            return er;
        }

        uint64_t launch_val = cpu->launched ? 0 : 1;  // 1 = vmlaunch, 0 = vmresume
        uint64_t* regs = cpu->regs;
        uint64_t result;

        // a vm exit loads rflags=0x2 (sdm 28.5.3), so keep interrupts off across the msr swap
        // and restore the caller's if afterwards; a host irq that caused an external-interrupt
        // exit is taken right at the popf.
        uint64_t host_flags;
        asm volatile("pushfq; popq %0; cli" : "=r"(host_flags) : : "memory");
        uint64_t host_msr[6];
        const int nsw = sw_msr_count();
        SetCurrent(cpu);
        // cr2 is not in the vmcs: without this the guest runs on whatever the last host page
        // fault left there, and a host fault between two entries replaces the address its own
        // fault handler has not read yet
        asm volatile("mov %0, %%cr2" : : "r"(cpu->cr2) : "memory");
        for (int i = 0; i < nsw; i++) {
            host_msr[i] = ReadMSR(g_switched_msr_ids[i]);
            WriteMSR(g_switched_msr_ids[i], cpu->sw_msr[i]);
        }

        // the vm-exit handler (label 3 in the inline asm below) finds regs[] and the guest
        // fx image through this block, which sits on the host stack: no globals, so
        // several cpus can run vcpus at once
        alignas(16) uint8_t host_fx[512];
        cpu->ctx[0] = (uint64_t)regs; cpu->ctx[1] = (uint64_t)cpu->fx;
        uint64_t* ctxp = cpu->ctx;       // heap, not a stack local: gcc would hand the asm %rsp itself
        asm volatile("fxsave %0" : "=m"(host_fx) : : "memory");

        // register layout in regs[] - intel standard (modrm) ordering:
        //   0=rax, 1=rcx, 2=rdx, 3=rbx, 4=(rsp - in vmcs), 5=rbp,
        //   6=rsi, 7=rdi, 8=r8, 9=r9, ..., 15=r15
        // rsp and rip live in vmcs guest-state fields, not in regs[].

        asm volatile(
            "push %%rbx\n\t"
            "push %%rbp\n\t"
            "push %%r12\n\t"
            "push %%r13\n\t"
            "push %%r14\n\t"
            "push %%r15\n\t"

            "push %[ctx]\n\t"
            // on vm-exit the cpu restores rsp from this value, so we
            // land back on our stack with callee-saved regs below us.
            "mov %%rsp, %%rax\n\t"
            "mov $0x6C14, %%rdx\n\t"        // vmcs_host_rsp
            "vmwrite %%rax, %%rdx\n\t"

            // on vm-exit the cpu jumps here so we can save guest gprs.
            "lea 3f(%%rip), %%rax\n\t"
            "mov $0x6C16, %%rdx\n\t"        // vmcs_host_rip
            "vmwrite %%rax, %%rdx\n\t"

            // after loading, callee-saved regs hold guest values, which
            // would invalidate rbp-relative memory operands and the
            // register holding %[regs].
            "test %[launch], %[launch]\n\t"

            // guest fpu/sse in place last, so no host code runs on it
            "mov (%%rsp), %%rax\n\t"
            "mov 8(%%rax), %%rax\n\t"
            "fxrstor (%%rax)\n\t"

            // %[regs] is in a callee-saved register chosen by gcc.
            // we must copy it to rax before loading guest gprs, because
            // the callee-saved reg will be overwritten with the guest value.
            "mov %[regs], %%rax\n\t"

            "mov 8(%%rax),  %%rcx\n\t"      // regs[1]  = rcx
            "mov 16(%%rax), %%rdx\n\t"      // regs[2]  = rdx
            "mov 24(%%rax), %%rbx\n\t"      // regs[3]  = rbx
            // regs[4] = rsp - loaded by vmcs, skip
            "mov 40(%%rax), %%rbp\n\t"      // regs[5]  = rbp
            "mov 48(%%rax), %%rsi\n\t"      // regs[6]  = rsi
            "mov 56(%%rax), %%rdi\n\t"      // regs[7]  = rdi
            "mov 64(%%rax), %%r8\n\t"       // regs[8]  = r8
            "mov 72(%%rax), %%r9\n\t"       // regs[9]  = r9
            "mov 80(%%rax), %%r10\n\t"      // regs[10] = r10
            "mov 88(%%rax), %%r11\n\t"      // regs[11] = r11
            "mov 96(%%rax), %%r12\n\t"      // regs[12] = r12
            "mov 104(%%rax),%%r13\n\t"      // regs[13] = r13
            "mov 112(%%rax),%%r14\n\t"      // regs[14] = r14
            "mov 120(%%rax),%%r15\n\t"      // regs[15] = r15
            "mov 0(%%rax),  %%rax\n\t"      // regs[0]  = rax (must be last)

            "jz 1f\n\t"                     // zf=1 means launch==0, so vmresume is used.
            "vmlaunch\n\t"
            "jmp 2f\n\t"                    // vmlaunch failed
            "1:\n\t"
            "vmresume\n\t"
            // fall through = vmresume failed

            // cf or zf is set, we never entered the guest.
            "2:\n\t"
            "mov $1, %%rax\n\t"             // rax = 1 (error flag)
            "jmp 4f\n\t"

            // cpu jumped here after a vm-exit.  all gprs hold guest
            // values.  rsp = host_rsp (our stack after callee pushes).
            "3:\n\t"
            // save guest rax to stack; we need a scratch register.
            "push %%rax\n\t"

            // regs[] through the context block on the stack (one push below the saved rax)
            "mov 8(%%rsp), %%rax\n\t"
            "mov (%%rax), %%rax\n\t"

            // save guest gprs - intel standard (modrm) order
            "mov %%rcx, 8(%%rax)\n\t"       // regs[1]  = rcx
            "mov %%rdx, 16(%%rax)\n\t"      // regs[2]  = rdx
            "mov %%rbx, 24(%%rax)\n\t"      // regs[3]  = rbx
            // regs[4] = rsp - in vmcs, skip
            "mov %%rbp, 40(%%rax)\n\t"      // regs[5]  = rbp
            "mov %%rsi, 48(%%rax)\n\t"      // regs[6]  = rsi
            "mov %%rdi, 56(%%rax)\n\t"      // regs[7]  = rdi
            "mov %%r8,  64(%%rax)\n\t"      // regs[8]  = r8
            "mov %%r9,  72(%%rax)\n\t"      // regs[9]  = r9
            "mov %%r10, 80(%%rax)\n\t"      // regs[10] = r10
            "mov %%r11, 88(%%rax)\n\t"      // regs[11] = r11
            "mov %%r12, 96(%%rax)\n\t"      // regs[12] = r12
            "mov %%r13, 104(%%rax)\n\t"     // regs[13] = r13
            "mov %%r14, 112(%%rax)\n\t"     // regs[14] = r14
            "mov %%r15, 120(%%rax)\n\t"     // regs[15] = r15

            // recover guest rax from the stack and save it
            "pop %%rcx\n\t"                 // guest rax
            "mov %%rcx, 0(%%rax)\n\t"       // regs[0]  = rax
            "mov (%%rsp), %%rax\n\t"             // guest fpu/sse out
            "mov 8(%%rax), %%rcx\n\t"
            "fxsave (%%rcx)\n\t"

            "xor %%eax, %%eax\n\t"          // rax = 0 (success)
            // fall through to label 4

            "4:\n\t"
            "add $8, %%rsp\n\t"
            "pop %%r15\n\t"
            "pop %%r14\n\t"
            "pop %%r13\n\t"
            "pop %%r12\n\t"
            "pop %%rbp\n\t"
            "pop %%rbx\n\t"

            // early-clobber: without '&' gcc put [launch] in rax, which the
            // asm overwrites with the host_rip label before the test, so
            // every entry was a vmlaunch and the second one failed
            : "=&a"(result)
            : [regs] "r"(regs), [launch] "r"(launch_val), [ctx] "r"(ctxp)
            : "rcx", "rdx", "rdi", "rsi",
              "r8", "r9", "r10", "r11", "cc", "memory"
        );

        asm volatile("mov %%cr2, %0" : "=r"(cpu->cr2));          // interrupts are still off
        asm volatile("fxrstor %0" : : "m"(host_fx) : "memory");
        for (int i = 0; i < nsw; i++) {
            cpu->sw_msr[i] = ReadMSR(g_switched_msr_ids[i]);
            WriteMSR(g_switched_msr_ids[i], host_msr[i]);
        }
        asm volatile("pushq %0; popfq" : : "r"(host_flags) : "memory", "cc");
        // a caller running with interrupts off (the kurono.cli=1 boot shell runs
        // before the scheduler, with if=0) never takes the host interrupt that
        // caused an external-interrupt exit, so every following entry exited at
        // once: the "interrupt storm". give it a one-instruction window.
        if (result == 0 && !(host_flags & 0x200) && (VMRead(VMCS_EXIT_REASON) & 0xFFFF) == 1)
            asm volatile("sti; nop; cli" : : : "memory");

        if (result != 0) {
            uint64_t err_code = VMRead(VMCS_VM_INSTR_ERROR);
            last_vm_instr_error = (uint32_t)err_code;
            last_vm_entry_guest_rip = VMRead(VMCS_GUEST_RIP);
            last_vm_entry_guest_cr0 = VMRead(VMCS_GUEST_CR0);
            last_vm_entry_guest_cr4 = VMRead(VMCS_GUEST_CR4);
            SerialLogger::Log("VMM: VM entry failed, error=");
            SerialLogger::LogDec((int)err_code);
            SerialLogger::Log(" guest_rip=0x");
            SerialLogger::LogHex(last_vm_entry_guest_rip);
            SerialLogger::Log(" guest_cr0=0x");
            SerialLogger::LogHex(last_vm_entry_guest_cr0);
            SerialLogger::Log(" guest_cr4=0x");
            SerialLogger::LogHex(last_vm_entry_guest_cr4);
            SerialLogger::Log("\r\n");
            if (err_code == 7 || err_code == 8) DumpVMXControlDiag();
            cpu->exit_reason = 0xFFFFFFFF;
            return -1;
        }

        // read vm-exit information from vmcs
        cpu->exit_reason = VMRead(VMCS_EXIT_REASON);
        cpu->exit_qualification = VMRead(VMCS_EXIT_QUALIFICATION);

        // an exit in the middle of event delivery (idt-vectoring info valid,
        // sdm 28.2.4) must have that event re-injected or it is lost
        {
            uint32_t vinfo = (uint32_t)VMRead(0x4408);
            if (vinfo & (1u << 31)) {
                VMWrite(VMCS_ENTRY_INT_INFO, vinfo & ~(1u << 12));
                if (vinfo & (1u << 11)) VMWrite(VMCS_ENTRY_EXCEPTION_ERROR, VMRead(0x440A));
                uint32_t t = (vinfo >> 8) & 7;
                if (t == 4 || t == 5 || t == 6)
                    VMWrite(VMCS_ENTRY_INSTR_LENGTH, VMRead(VMCS_EXIT_INSTR_LENGTH));
            }
        }

        if (cpu->exit_reason & 0x80000000u) {
            // vm-entry failure while loading guest state (sdm 26.8). the caller sees a negative
            // value, and a caller that ignores it stops silently.
            last_vm_instr_error = cpu->exit_reason;
            SerialLogger::Log("VMM: VM entry failed on guest state, exit_reason=0x");
            SerialLogger::LogHex(cpu->exit_reason);
            SerialLogger::Log(" qual=0x");
            SerialLogger::LogHex64(cpu->exit_qualification);
            SerialLogger::Log("\r\n");
            DumpVCPUState(cpu);
            return -1;
        }
        if (!cpu->launched) cpu->launched = true;
        return (int)cpu->exit_reason;

    } else if (cpu->type == VIRT_AMD_SVM) {
        // amd-v: must manually save/restore guest gprs around vmrun
        // vmcb auto-saves/restores rax only. all other gprs must be
        // loaded from cpu->regs[] before vmrun and saved back after.
        uint64_t phys = KernelPhysOf(cpu->vmcb);
        uint64_t* regs = cpu->regs;

        // write guest rax to vmcb (hardware loads it from there)
        cpu->vmcb->rax = regs[0];

        // set global pointer for asm exit path
        g_svm_guest_regs = regs;

        asm volatile(
            // save host callee-saved registers
            "push %%rbx\n\t"
            "push %%rbp\n\t"
            "push %%r12\n\t"
            "push %%r13\n\t"
            "push %%r14\n\t"
            "push %%r15\n\t"

            // copy regs pointer to rax (before we overwrite callee-saved regs)
            "mov %[regs], %%rax\n\t"

            // load guest gprs from cpu->regs[]
            "mov 8(%%rax),  %%rcx\n\t"      // regs[1] = rcx
            "mov 16(%%rax), %%rdx\n\t"      // regs[2] = rdx
            "mov 24(%%rax), %%rbx\n\t"      // regs[3] = rbx
            // regs[4] = rsp - in vmcb, skip
            "mov 40(%%rax), %%rbp\n\t"      // regs[5] = rbp
            "mov 48(%%rax), %%rsi\n\t"      // regs[6] = rsi  (boot_params!)
            "mov 56(%%rax), %%rdi\n\t"      // regs[7] = rdi
            "mov 64(%%rax), %%r8\n\t"
            "mov 72(%%rax), %%r9\n\t"
            "mov 80(%%rax), %%r10\n\t"
            "mov 88(%%rax), %%r11\n\t"
            "mov 96(%%rax), %%r12\n\t"
            "mov 104(%%rax),%%r13\n\t"
            "mov 112(%%rax),%%r14\n\t"
            "mov 120(%%rax),%%r15\n\t"

            // load vmcb physical address into rax and run guest
            "mov %[phys], %%rax\n\t"
            "vmrun\n\t"
            // guest rax is auto-saved to vmcb by hardware
            // all other gprs still hold guest values - save them

            "push %%rax\n\t"                // save guest rax (scratch)
            "movabs $g_svm_guest_regs, %%rax\n\t"
            "mov (%%rax), %%rax\n\t"         // rax = &regs[0]

            "mov %%rcx, 8(%%rax)\n\t"       // regs[1] = rcx
            "mov %%rdx, 16(%%rax)\n\t"      // regs[2] = rdx
            "mov %%rbx, 24(%%rax)\n\t"      // regs[3] = rbx
            "mov %%rbp, 40(%%rax)\n\t"      // regs[5] = rbp
            "mov %%rsi, 48(%%rax)\n\t"      // regs[6] = rsi
            "mov %%rdi, 56(%%rax)\n\t"      // regs[7] = rdi
            "mov %%r8,  64(%%rax)\n\t"
            "mov %%r9,  72(%%rax)\n\t"
            "mov %%r10, 80(%%rax)\n\t"
            "mov %%r11, 88(%%rax)\n\t"
            "mov %%r12, 96(%%rax)\n\t"
            "mov %%r13, 104(%%rax)\n\t"
            "mov %%r14, 112(%%rax)\n\t"
            "mov %%r15, 120(%%rax)\n\t"

            "pop %%rcx\n\t"                  // recover guest rax
            "mov %%rcx, 0(%%rax)\n\t"        // regs[0] = rax

            // restore host callee-saved registers
            "pop %%r15\n\t"
            "pop %%r14\n\t"
            "pop %%r13\n\t"
            "pop %%r12\n\t"
            "pop %%rbp\n\t"
            "pop %%rbx\n\t"
            :
            : [phys] "r"(phys), [regs] "r"(regs)
            : "rax", "rcx", "rdx", "rdi", "rsi",
              "r8", "r9", "r10", "r11", "cc", "memory"
        );

        // read back guest rax from vmcb (hardware saved it)
        regs[0] = cpu->vmcb->rax;

        cpu->launched = true;
        cpu->exit_reason = (uint32_t)cpu->vmcb->exit_code;
        cpu->exit_qualification = (uint32_t)cpu->vmcb->exit_info1;
        return (int)cpu->exit_reason;
    }
    return -1;
}

// vcpus on schedulable threads
//
// RunVCPU above swaps six msrs and both fpu images around every single entry and writes the host
// rsp and rip again each time. a vcpu thread stays in the kernel for many entries, so all of that
// moves into LoadHere / PutHere and an entry is the registers, the fpu image and tsc_aux.
extern "C" int  vmx_enter_asm(uint64_t* regs, uint8_t* fx, uint64_t launch, uint64_t* host_rsp);
extern "C" void vmx_exit_stub();
__asm__(
    ".text\n.balign 16\n.globl vmx_enter_asm\nvmx_enter_asm:\n"
    "  push %rbx\n  push %rbp\n  push %r12\n  push %r13\n  push %r14\n  push %r15\n"
    "  push %rdi\n  push %rsi\n"                       // 8(%rsp) = regs, (%rsp) = fx
    "  cmp %rsp, (%rcx)\n  je 1f\n"
    "  mov %rsp, (%rcx)\n  mov $0x6C14, %eax\n  vmwrite %rsp, %rax\n"
    "1:\n"
    "  test %rdx, %rdx\n"                              // zf: resume. nothing below touches flags
    "  fxrstor64 (%rsi)\n"
    "  mov %rdi, %rax\n"
    "  mov 8(%rax), %rcx\n  mov 16(%rax), %rdx\n  mov 24(%rax), %rbx\n  mov 40(%rax), %rbp\n"
    "  mov 48(%rax), %rsi\n  mov 56(%rax), %rdi\n  mov 64(%rax), %r8\n  mov 72(%rax), %r9\n"
    "  mov 80(%rax), %r10\n  mov 88(%rax), %r11\n  mov 96(%rax), %r12\n  mov 104(%rax), %r13\n"
    "  mov 112(%rax), %r14\n  mov 120(%rax), %r15\n  mov 0(%rax), %rax\n"
    "  jnz 2f\n  vmresume\n  jmp 3f\n2:\n  vmlaunch\n3:\n"
    "  mov $1, %eax\n  jmp 4f\n"                       // never got in
    ".globl vmx_exit_stub\nvmx_exit_stub:\n"
    "  push %rax\n  mov 16(%rsp), %rax\n"
    "  mov %rcx, 8(%rax)\n  mov %rdx, 16(%rax)\n  mov %rbx, 24(%rax)\n  mov %rbp, 40(%rax)\n"
    "  mov %rsi, 48(%rax)\n  mov %rdi, 56(%rax)\n  mov %r8, 64(%rax)\n  mov %r9, 72(%rax)\n"
    "  mov %r10, 80(%rax)\n  mov %r11, 88(%rax)\n  mov %r12, 96(%rax)\n  mov %r13, 104(%rax)\n"
    "  mov %r14, 112(%rax)\n  mov %r15, 120(%rax)\n"
    "  pop %rcx\n  mov %rcx, 0(%rax)\n"
    "  mov (%rsp), %rcx\n  fxsave64 (%rcx)\n"
    "  xor %eax, %eax\n"
    "4:\n"
    "  add $16, %rsp\n"
    "  pop %r15\n  pop %r14\n  pop %r13\n  pop %r12\n  pop %rbp\n  pop %rbx\n  ret\n"
);

static int g_vpid_ok = -1;
bool VMM::HasVpid() {
    if (g_vpid_ok < 0) {
        uint64_t c2 = 0, cap = 0;
        SafeReadMSR(MSR_IA32_VMX_PROCBASED_CTLS2, c2);
        SafeReadMSR(0x48C, cap);                                   // ept_vpid_cap: invvpid + single context
        g_vpid_ok = ((c2 >> 32) & PROC2_ENABLE_VPID) && ((cap >> 32) & 1) && ((cap >> 41) & 1) ? 1 : 0;
    }
    return g_vpid_ok > 0;
}

void VMM::FlushVpid(vCPU* cpu) {
    if (!cpu->vpid) return;
    if (HvCalls::On()) { HvCalls::Forget(cpu->vmcs); return; }
    struct { uint64_t vpid, addr; } d = { cpu->vpid, 0 };
    asm volatile("invvpid %0, %1" : : "m"(d), "r"((uint64_t)1) : "cc", "memory");
}

// avx for a guest on vcpu threads. the kernel and the native programs run without xsave, so xcr0 and
// cr4.osxsave are the guest's from LoadHere to PutHere and the upper halves of its vector registers
// simply stay in the cpu between two entries: the kernel only has old style sse code, which leaves
// them alone. the lower halves are in the fxsave image that every entry swaps.
static int g_avx_ok = -1;
bool VMM::AvxOk() {
    if (g_avx_ok < 0) {
        uint32_t a, b, c, d;
        asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
        g_avx_ok = (c & (1u << 26)) && (c & (1u << 28)) && !Hypervisor::HasFlag("kurono.vm.avx=0") ? 1 : 0;
        if (g_avx_ok) {
            asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0xD), "c"(0));
            if ((a & 7) != 7) g_avx_ok = 0;
        }
    }
    return g_avx_ok > 0;
}
void VMM::ResetXs(vCPU* cpu) {
    if (!cpu || !cpu->xs) return;
    for (int i = 0; i < 832; i++) cpu->xs[i] = 0;
    cpu->xcr0 = HvCalls::On() ? 3 : 1;      // x87; ring -1 needs sse state on under the hypervisor
}
void VMM::GiveAvx(vCPU* cpu) {
    if (!cpu || cpu->type != VIRT_INTEL_VTX || !AvxOk()) return;
    if (!cpu->xs) cpu->xs = (uint8_t*)AllocAligned(832, 64);
    ResetXs(cpu);
}
static uint64_t g_hw_xcr0[SMP_MAX_CPUS];               // what each cpu has now, 0 = not asked yet
static void set_xcr0(uint64_t v) {                      // cr4.osxsave is on
    uint64_t& hw = g_hw_xcr0[vcpu_cpu()];
    if (!hw) { uint32_t a, d; asm volatile("xgetbv" : "=a"(a), "=d"(d) : "c"(0)); hw = ((uint64_t)d << 32) | a; }
    if (hw == v) return;
    asm volatile("xsetbv" : : "c"(0), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)));
    hw = v;
}
bool VMM::GuestXsetbv(vCPU* cpu, uint64_t v) {
    // xcr0 = 1 is legal (x87 only). ring -1 turns sse state on around its own sse code
    // (hv_draw.cpp Aside), so it is no reason to refuse it here.
    if (!cpu->xs || !cpu->loaded || !(v & 1) || (v & ~7ull) || ((v & 4) && !(v & 2))) return false;
    cpu->xcr0 = v;
    set_xcr0(v);
    return true;
}

bool VMM::LoadHere(vCPU* cpu) {
    if (!cpu || cpu->loaded) return false;
    if (!vmx_here() && !VMXOn()) return false;
    if (!VMPtrLoad(cpu->vmcs)) return false;
    if (cpu->xs) {                                                 // before the host cr4 goes into the vmcs
        const uint64_t cr4 = ReadCR4();
        cpu->host_osx = (cr4 >> 18) & 1;
        if (!cpu->host_osx) WriteCR4(cr4 | (1ull << 18));
        set_xcr0(cpu->xcr0);
        if (cpu->xcr0 & 4) asm volatile("xrstor64 %0" : : "m"(*(const uint8_t (*)[832])cpu->xs), "a"(4), "d"(0));
    }
    if (HvCalls::On()) { SetCurrent(cpu); return cpu->loaded = true; }     // msrs, host state and translations: switched below
    SetupVMCSHostState(cpu);
    VMWrite(VMCS_HOST_RIP, (uint64_t)(uintptr_t)&vmx_exit_stub);
    cpu->host_rsp = 0;
    const int n = sw_msr_count();
    for (int i = 0; i < 5; i++) { cpu->host_sw[i] = ReadMSR(g_switched_msr_ids[i]); WriteMSR(g_switched_msr_ids[i], cpu->sw_msr[i]); }
    cpu->host_sw[5] = n > 5 ? ReadMSR(g_switched_msr_ids[5]) : 0;
    SetCurrent(cpu);
    const uint32_t here = vcpu_cpu();
    if (cpu->last_cpu != here) FlushVpid(cpu);                     // stale entries of an earlier visit
    cpu->last_cpu = here;
    cpu->loaded = true;
    return true;
}

void VMM::PutHere(vCPU* cpu) {
    if (!cpu || !cpu->loaded) return;
    // the guest changes kernel_gs_base with swapgs, no exit: read all of them back
    if (!HvCalls::On()) for (int i = 0; i < 5; i++) { cpu->sw_msr[i] = ReadMSR(g_switched_msr_ids[i]); WriteMSR(g_switched_msr_ids[i], cpu->host_sw[i]); }
    VMClear(cpu->vmcs);
    if (cpu->xs) {
        if (cpu->xcr0 & 4) {
            asm volatile("xsave64 %0" : "+m"(*(uint8_t (*)[832])cpu->xs) : "a"(4), "d"(0));
            asm volatile("vzeroupper");                            // nothing of the guest stays behind, and sse code runs at full speed
        }
        // xcr0 stays as it is: without cr4.osxsave nobody can use it
        if (!cpu->host_osx) WriteCR4(ReadCR4() & ~(1ull << 18));
    }
    cpu->launched = false;
    cpu->loaded = false;
    SetCurrent(nullptr);
}

// what an exit leaves to do, the same for both ways in
static bool event_back(vCPU* cpu) {
    const uint32_t vinfo = (uint32_t)VMM::VMRead(0x4408);
    if (!(vinfo & (1u << 31))) return false;
    VMM::VMWrite(VMCS_ENTRY_INT_INFO, vinfo & ~(1u << 12));
    if (vinfo & (1u << 11)) VMM::VMWrite(VMCS_ENTRY_EXCEPTION_ERROR, VMM::VMRead(0x440A));
    const uint32_t t = (vinfo >> 8) & 7;
    if (t == 4 || t == 5 || t == 6) VMM::VMWrite(VMCS_ENTRY_INSTR_LENGTH, VMM::VMRead(VMCS_EXIT_INSTR_LENGTH));
    (void)cpu;
    return true;
}
static int enter_calls(vCPU* cpu) {
    const int bad = HvCalls::Run(cpu->vmcs, cpu->regs, cpu->fx, &cpu->cr2, cpu->sw_msr);
    { uint32_t mx = 0x1F80; uint16_t cw = 0x37F; asm volatile("ldmxcsr %0; fnclex; fldcw %1" : : "m"(mx), "m"(cw)); }
    if (bad) { cpu->exit_reason = 0xFFFFFFFF; return -1; }
    cpu->launched = true;
    bool ok = false;
    cpu->exit_reason = (uint32_t)VMM::VMRead(VMCS_EXIT_REASON, &ok);
    if (!ok) { SerialLogger::Log("VMM: the exit reason could not be read\r\n"); cpu->exit_reason = 0xFFFFFFFF; return -1; }
    if ((cpu->exit_reason & 0xFFFF) == 0 || (cpu->exit_reason & 0xFFFF) > 7) cpu->exit_qualification = VMM::VMRead(VMCS_EXIT_QUALIFICATION);
    if (cpu->exit_reason & 0x80000000u) {
        SerialLogger::Log("VMM: vcpu entry failed on guest state, exit_reason=0x"); SerialLogger::LogHex(cpu->exit_reason); SerialLogger::Log("\r\n");
        VMM::DumpVCPUState(cpu);
        return -1;
    }
    // an event the hypervisor had no time to hand over is still in the entry field
    cpu->inj_valid = event_back(cpu) || ((VMM::VMRead(VMCS_ENTRY_INT_INFO) >> 31) & 1);
    return (int)cpu->exit_reason;
}

int VMM::EnterLoaded(vCPU* cpu) {
    if (HvCalls::On()) return enter_calls(cpu);
    const bool aux = sw_msr_count() > 5 && cpu->sw_msr[5] != cpu->host_sw[5];
    uint64_t c2;
    asm volatile("mov %%cr2, %0" : "=r"(c2));
    if (c2 != cpu->cr2) asm volatile("mov %0, %%cr2" : : "r"(cpu->cr2) : "memory");
    if (aux) WriteMSR(0xC0000103, cpu->sw_msr[5]);
    const int bad = vmx_enter_asm(cpu->regs, cpu->fx, cpu->launched ? 0 : 1, &cpu->host_rsp);
    // before anything asks which cpu this is: the fast path of that question reads tsc_aux
    if (aux) WriteMSR(0xC0000103, cpu->host_sw[5]);
    asm volatile("mov %%cr2, %0" : "=r"(cpu->cr2));
    { uint32_t mx = 0x1F80; uint16_t cw = 0x37F; asm volatile("ldmxcsr %0; fnclex; fldcw %1" : : "m"(mx), "m"(cw)); }
    if (bad) {
        const uint64_t err = VMRead(VMCS_VM_INSTR_ERROR);
        SerialLogger::Log("VMM: vcpu entry failed, error="); SerialLogger::LogDec((int)err);
        SerialLogger::Log(" rip=0x"); SerialLogger::LogHex64(VMRead(VMCS_GUEST_RIP)); SerialLogger::Log("\r\n");
        cpu->exit_reason = 0xFFFFFFFF;
        return -1;
    }
    cpu->launched = true;
    cpu->exit_reason = (uint32_t)VMRead(VMCS_EXIT_REASON);
    if ((cpu->exit_reason & 0xFFFF) == 0 || (cpu->exit_reason & 0xFFFF) > 7) cpu->exit_qualification = VMRead(VMCS_EXIT_QUALIFICATION);
    if (cpu->exit_reason & 0x80000000u) {
        SerialLogger::Log("VMM: vcpu entry failed on guest state, exit_reason=0x"); SerialLogger::LogHex(cpu->exit_reason); SerialLogger::Log("\r\n");
        DumpVCPUState(cpu);
        return -1;
    }
    // an exit in the middle of event delivery puts that event back (sdm 28.2.4)
    const uint32_t vinfo = (uint32_t)VMRead(0x4408);
    cpu->inj_valid = false;
    if (vinfo & (1u << 31)) {
        VMWrite(VMCS_ENTRY_INT_INFO, vinfo & ~(1u << 12));
        if (vinfo & (1u << 11)) VMWrite(VMCS_ENTRY_EXCEPTION_ERROR, VMRead(0x440A));
        const uint32_t t = (vinfo >> 8) & 7;
        if (t == 4 || t == 5 || t == 6) VMWrite(VMCS_ENTRY_INSTR_LENGTH, VMRead(VMCS_EXIT_INSTR_LENGTH));
        cpu->inj_valid = true;
    }
    return (int)cpu->exit_reason;
}

//  vmcs setup (intel vt-x)

void VMM::SetupVMCSControls(vCPU* cpu) {
    (void)cpu;

    // sdm a.2: when ia32_vmx_basic bit 55 is set, the true_* msrs give the real
    // allowed-0 bits. the legacy msrs report cr3-load/store and invlpg exiting
    // as must-be-1, which made every kpti cr3 switch a vm exit
    uint64_t basic_msr = ReadMSR(MSR_IA32_VMX_BASIC);
    bool use_true = (basic_msr >> 55) & 1;

    // read allowed pin-based controls
    uint64_t pin_msr = ReadMSR(use_true ? MSR_IA32_VMX_TRUE_PINBASED : MSR_IA32_VMX_PINBASED_CTLS);
    uint32_t pin_allowed0 = (uint32_t)(pin_msr & 0xFFFFFFFF);
    uint32_t pin_allowed1 = (uint32_t)(pin_msr >> 32);
    uint32_t pin_controls = PIN_EXTERNAL_INT_EXIT | PIN_NMI_EXIT;
    pin_controls |= pin_allowed0;
    pin_controls &= pin_allowed1;
    VMWrite(VMCS_PIN_BASED_CONTROLS, pin_controls);

    // primary processor-based controls
    uint64_t proc_msr = ReadMSR(use_true ? MSR_IA32_VMX_TRUE_PROCBASED : MSR_IA32_VMX_PROCBASED_CTLS);
    uint32_t proc_allowed0 = (uint32_t)(proc_msr & 0xFFFFFFFF);
    uint32_t proc_allowed1 = (uint32_t)(proc_msr >> 32);
    uint32_t proc_controls = PROC_HLT_EXIT | PROC_IO_EXIT | PROC_SECONDARY_CONTROLS
                           | PROC_MOV_DR_EXIT | PROC_MSR_BITMAPS;
    proc_controls |= proc_allowed0;
    proc_controls &= proc_allowed1;
    VMWrite(VMCS_PROC_BASED_CONTROLS, proc_controls);

    // secondary processor-based controls
    if (proc_controls & PROC_SECONDARY_CONTROLS) {
        uint64_t proc2_msr = ReadMSR(MSR_IA32_VMX_PROCBASED_CTLS2);
        uint32_t proc2_allowed0 = (uint32_t)(proc2_msr & 0xFFFFFFFF);
        uint32_t proc2_allowed1 = (uint32_t)(proc2_msr >> 32);
        uint32_t proc2_controls = PROC2_ENABLE_EPT | PROC2_ENABLE_RDTSCP
                                | PROC2_UNRESTRICTED_GUEST;
        proc2_controls |= proc2_allowed0;
        proc2_controls &= proc2_allowed1;
        // pause-loop exiting: a vcpu spinning on a lock another vcpu holds gives its turn up
        if (proc2_allowed1 & (1u << 10)) {
            proc2_controls |= (1u << 10);
            VMWrite(0x4020, 128);      // ple gap
            VMWrite(0x4022, 4096);     // ple window
        }
        VMWrite(VMCS_PROC_BASED_CONTROLS2, proc2_controls);
    }

    // vm-exit controls - must set host_addr_space_size (bit 9) for 64-bit host
    uint64_t exit_msr = ReadMSR(use_true ? MSR_IA32_VMX_TRUE_EXIT : MSR_IA32_VMX_EXIT_CTLS);
    uint32_t exit_allowed0 = (uint32_t)(exit_msr & 0xFFFFFFFF);
    uint32_t exit_allowed1 = (uint32_t)(exit_msr >> 32);
    uint32_t exit_controls = VM_EXIT_HOST_ADDR_SPACE_SIZE; // 64-bit host
    // without these the guest runs on the host efer (lme/nxe/sce set) and its
    // own wrmsr efer goes nowhere, so the 64-bit switch in startup_32 breaks
    exit_controls |= VM_EXIT_SAVE_EFER | VM_EXIT_LOAD_EFER;
    exit_controls |= exit_allowed0;
    exit_controls &= exit_allowed1;
    VMWrite(VMCS_EXIT_CONTROLS, exit_controls);

    // vm-entry controls
    uint64_t entry_msr = ReadMSR(use_true ? MSR_IA32_VMX_TRUE_ENTRY : MSR_IA32_VMX_ENTRY_CTLS);
    uint32_t entry_allowed0 = (uint32_t)(entry_msr & 0xFFFFFFFF);
    uint32_t entry_allowed1 = (uint32_t)(entry_msr >> 32);
    uint32_t entry_controls = VM_ENTRY_LOAD_EFER;
    entry_controls |= entry_allowed0;
    entry_controls &= entry_allowed1;
    VMWrite(VMCS_ENTRY_CONTROLS, entry_controls);

    // #DB, #AC and #MC are intercepted (as under the hypervisor): their exit
    // qualification carries the DR6 bits, and a delivery loop comes out.
    VMWrite(VMCS_EXCEPTION_BITMAP, EXC_INTERCEPT);

    // vmcs link pointer - must be all-ones when not using vmcs shadowing
    // this is a 64-bit vmcs field; a single vmwrite sets all 64 bits on a
    // 64-bit host.  do not write field+1 - that targets a different encoding.
    VMWrite(VMCS_VMCS_LINK_PTR, 0xFFFFFFFFFFFFFFFFULL);

    // guest activity state = active (0)
    VMWrite(VMCS_GUEST_ACTIVITY, 0);
    VMWrite(VMCS_GUEST_INTERRUPTIBILITY, 0);
}

void VMM::SetupVMCSHostState(vCPU* cpu) {
    (void)cpu;

    // host cr0/cr3/cr4
    VMWrite(VMCS_HOST_CR0, ReadCR0());
    // the kernel root, not whatever this task happened to run on: a vm exit
    // loads host cr3 without telling the vmm, and a user root recorded here
    // could be freed and recycled while the vcpu still exits onto it.
    uint64_t hcr3 = SMP::KernelCr3();
    VMWrite(VMCS_HOST_CR3, hcr3 ? hcr3 : ReadCR3());
    VMWrite(VMCS_HOST_CR4, ReadCR4());

    // host selectors
    uint16_t cs, ss, ds, es, fs, gs, tr;
    asm volatile("mov %%cs, %0" : "=r"(cs));
    asm volatile("mov %%ss, %0" : "=r"(ss));
    asm volatile("mov %%ds, %0" : "=r"(ds));
    asm volatile("mov %%es, %0" : "=r"(es));
    asm volatile("mov %%fs, %0" : "=r"(fs));
    asm volatile("mov %%gs, %0" : "=r"(gs));
    asm volatile("str %0"       : "=r"(tr));
    cs &= 0xF8;
    ss &= 0xF8;
    ds &= 0xF8;
    es &= 0xF8;
    fs &= 0xF8;
    gs &= 0xF8;
    tr &= 0xF8;

    VMWrite(VMCS_HOST_CS_SEL, cs);
    VMWrite(VMCS_HOST_SS_SEL, ss);
    VMWrite(VMCS_HOST_DS_SEL, ds);
    VMWrite(VMCS_HOST_ES_SEL, es);
    VMWrite(VMCS_HOST_FS_SEL, fs);
    VMWrite(VMCS_HOST_GS_SEL, gs);
    VMWrite(VMCS_HOST_TR_SEL, tr);

    PackedDescriptorTablePtr gdtr;
    PackedDescriptorTablePtr idtr;
    asm volatile("sgdt %0" : "=m"(gdtr));
    asm volatile("sidt %0" : "=m"(idtr));

    VMWrite(VMCS_HOST_FS_BASE, ReadFSBase());
    VMWrite(VMCS_HOST_GS_BASE, ReadGSBase());
    VMWrite(VMCS_HOST_TR_BASE, ReadTRBase(tr));
    VMWrite(VMCS_HOST_GDTR_BASE, gdtr.base);
    VMWrite(VMCS_HOST_IDTR_BASE, idtr.base);
    VMWrite(VMCS_HOST_IA32_SYSENTER_CS, ReadMSR(0x174) & 0xFFFF);
    VMWrite(VMCS_HOST_IA32_SYSENTER_ESP, ReadMSR(0x175));
    VMWrite(VMCS_HOST_IA32_SYSENTER_EIP, ReadMSR(0x176));
    VMWrite(VMCS_HOST_IA32_EFER, ReadMSR(0xC0000080)); // restored by exit load-efer

    // host rip - point to the vm-exit return stub
    // host rsp - current stack pointer
    uint64_t rsp_val;
    asm volatile("mov %%rsp, %0" : "=r"(rsp_val));
    VMWrite(VMCS_HOST_RSP, rsp_val);
    VMWrite(VMCS_HOST_RIP, (uint64_t)(uintptr_t)&_vmm_host_return_stub);
}

void VMM::SetupVMCSGuestState(vCPU* cpu) {
    (void)cpu;

    // basic guest state: real mode at 0x7c00 (like bios boot)
    // cr0: et=1, ne=1, pe=0 (real mode).  must satisfy vmx fixed-bit
    // requirements from msr_ia32_vmx_cr0_fixed0/fixed1, but with unrestricted
    // guest enabled bits 0 (pe) and 31 (pg) are exempt.
    {
        uint64_t cr0 = 0x00000030; // et + ne, pe=0 (real mode)
        uint64_t fixed0 = 0, fixed1 = ~0ULL;
        SafeReadMSR(MSR_IA32_VMX_CR0_FIXED0, fixed0);
        SafeReadMSR(MSR_IA32_VMX_CR0_FIXED1, fixed1);
        // unrestricted guest relaxes pe and pg constraints
        fixed0 &= ~((1ULL << 0) | (1ULL << 31));
        fixed1 |=  ((1ULL << 0) | (1ULL << 31));
        cr0 |= fixed0;
        cr0 &= fixed1;
        VMWrite(VMCS_GUEST_CR0, cr0);
        VMWrite(VMCS_CR0_READ_SHADOW, 0x00000030); // guest sees original value
    }
    VMWrite(VMCS_GUEST_CR3, 0);
    VMWrite(VMCS_GUEST_CR4, 0);

    // guest selectors - real mode
    VMWrite(VMCS_GUEST_CS_SEL, 0x0000);
    VMWrite(VMCS_GUEST_CS_BASE, 0x00000000);
    VMWrite(VMCS_GUEST_CS_LIMIT, 0xFFFF);
    VMWrite(VMCS_GUEST_CS_AR, 0x009B);  // present, dpl0, code, r/x

    VMWrite(VMCS_GUEST_SS_SEL, 0x0000);
    VMWrite(VMCS_GUEST_SS_BASE, 0x00000000);
    VMWrite(VMCS_GUEST_SS_LIMIT, 0xFFFF);
    VMWrite(VMCS_GUEST_SS_AR, 0x0093);  // present, dpl0, data, r/w

    VMWrite(VMCS_GUEST_DS_SEL, 0x0000);
    VMWrite(VMCS_GUEST_DS_BASE, 0x00000000);
    VMWrite(VMCS_GUEST_DS_LIMIT, 0xFFFF);
    VMWrite(VMCS_GUEST_DS_AR, 0x0093);

    VMWrite(VMCS_GUEST_ES_SEL, 0x0000);
    VMWrite(VMCS_GUEST_ES_BASE, 0x00000000);
    VMWrite(VMCS_GUEST_ES_LIMIT, 0xFFFF);
    VMWrite(VMCS_GUEST_ES_AR, 0x0093);

    VMWrite(VMCS_GUEST_FS_SEL, 0x0000);
    VMWrite(VMCS_GUEST_FS_BASE, 0x00000000);
    VMWrite(VMCS_GUEST_FS_LIMIT, 0);
    VMWrite(VMCS_GUEST_FS_AR, 0x10000); // unusable null segment

    VMWrite(VMCS_GUEST_GS_SEL, 0x0000);
    VMWrite(VMCS_GUEST_GS_BASE, 0x00000000);
    VMWrite(VMCS_GUEST_GS_LIMIT, 0);
    VMWrite(VMCS_GUEST_GS_AR, 0x10000); // unusable null segment

    // tr (task register) - required to be present in vmcs
    VMWrite(VMCS_GUEST_TR_SEL, 0x0008);
    VMWrite(VMCS_GUEST_TR_BASE, 0x00000000);
    VMWrite(VMCS_GUEST_TR_LIMIT, 0x0067);
    VMWrite(VMCS_GUEST_TR_AR, 0x008B); // 32-bit busy tss, present

    // ldtr
    VMWrite(VMCS_GUEST_LDTR_SEL, 0x0000);
    VMWrite(VMCS_GUEST_LDTR_BASE, 0x00000000);
    VMWrite(VMCS_GUEST_LDTR_LIMIT, 0xFFFF);
    VMWrite(VMCS_GUEST_LDTR_AR, 0x10000); // unusable (bit 16)

    // gdtr/idtr
    VMWrite(VMCS_GUEST_GDTR_BASE, 0);
    VMWrite(VMCS_GUEST_GDTR_LIMIT, 0xFFFF);
    VMWrite(VMCS_GUEST_IDTR_BASE, 0);
    VMWrite(VMCS_GUEST_IDTR_LIMIT, 0x3FF); // real mode ivt

    // guest rip = 0x7c00 (boot sector), rsp = 0x7000, rflags = 0x02
    VMWrite(VMCS_GUEST_RIP, 0x7C00);
    VMWrite(VMCS_GUEST_RSP, 0x7000);
    VMWrite(VMCS_GUEST_RFLAGS, 0x00000002);  // bit 1 always set
    VMWrite(VMCS_GUEST_IA32_EFER, 0); // guest starts with long mode off
}

//  vmcb setup (amd-v / svm)

void VMM::SetupVMCBControls(vCPU* cpu) {
    if (!cpu || !cpu->vmcb) return;
    VMCB* vmcb = cpu->vmcb;

    // intercept important operations
    // with nested paging enabled, we don't need to intercept cr reads/writes
    // (the hardware handles them via npt). only intercept what we must.
    vmcb->intercept_cr_read  = 0;  // no cr read intercepts (npt handles)
    vmcb->intercept_cr_write = 0;  // no cr write intercepts (npt handles)

    vmcb->intercept_misc1 = SVM_INTERCEPT_CPUID | SVM_INTERCEPT_HLT
                          | SVM_INTERCEPT_IOIO | SVM_INTERCEPT_MSR;

    // intercept_misc2: vmmcall must be intercepted for vmcall bridge.
    // vmrun must be intercepted (required by amd spec for nested safety).
    // don't intercept intr/nmi - let guest handle them directly.
    vmcb->intercept_misc2 = SVM_INTERCEPT2_VMRUN | SVM_INTERCEPT2_VMMCALL;

    // guest asid (must be non-zero)
    vmcb->guest_asid = 1;

    // enable nested paging
    vmcb->np_enable = 1;

    // tlb control: flush all on first entry
    vmcb->tlb_control = 1;
}

void VMM::SetupVMCBGuestState(vCPU* cpu) {
    if (!cpu || !cpu->vmcb) return;
    VMCB* vmcb = cpu->vmcb;

    // real mode - start at 0x7c00
    vmcb->cs.selector = 0x0000;
    vmcb->cs.base     = 0x00000000;
    vmcb->cs.limit    = 0xFFFF;
    vmcb->cs.attrib   = 0x049B;  // present, read/execute, dpl=0

    vmcb->ss.selector = 0x0000;
    vmcb->ss.base     = 0x00000000;
    vmcb->ss.limit    = 0xFFFF;
    vmcb->ss.attrib   = 0x0493;

    vmcb->ds = vmcb->ss;
    vmcb->es = vmcb->ss;
    vmcb->fs = vmcb->ss;
    vmcb->gs = vmcb->ss;

    // gdt and idt - minimal real-mode
    vmcb->gdtr.base  = 0;
    vmcb->gdtr.limit = 0xFFFF;
    vmcb->idtr.base  = 0;
    vmcb->idtr.limit = 0x3FF;

    // control registers
    vmcb->cr0    = 0x00000030;  // et=1, nw=1 (no pe)
    vmcb->cr3    = 0;
    vmcb->cr4    = 0;
    vmcb->efer   = (1ULL << 12); // svme must be set
    vmcb->dr6    = 0xFFFF0FF0;
    vmcb->dr7    = 0x00000400;

    // execution state
    vmcb->rip    = 0x7C00;
    vmcb->rsp    = 0x7000;
    vmcb->rax    = 0;
    vmcb->rflags = 0x00000002;

    // pat - default value
    vmcb->g_pat  = 0x0007040600070406ULL;
}

//  debug / status

int VMM::GetActiveVCPUCount() { return vcpu_count; }

void VMM::DumpVCPUState(vCPU* cpu) {
    if (!cpu) return;
    SerialLogger::Log("=== vCPU #");
    SerialLogger::LogDec(cpu->vcpu_id);
    SerialLogger::Log(" State ===\r\n");

    SerialLogger::Log("  Type: ");
    SerialLogger::Log(cpu->type == VIRT_INTEL_VTX ? "Intel VT-x" : "AMD-V");
    SerialLogger::Log("\r\n");

    SerialLogger::Log("  Launched: ");
    SerialLogger::Log(cpu->launched ? "yes" : "no");
    SerialLogger::Log("\r\n");

    SerialLogger::Log("  Last exit reason: ");
    SerialLogger::LogHex(cpu->exit_reason);
    SerialLogger::Log("\r\n");

    SerialLogger::Log("  Exit qualification: ");
    SerialLogger::LogHex((uint32_t)cpu->exit_qualification);
    SerialLogger::Log("\r\n");

    if (cpu->type == VIRT_INTEL_VTX && vmx_here() && cpu->vmcs) {
        VMPtrLoad(cpu->vmcs);
        SerialLogger::Log("  Guest RIP: ");
        SerialLogger::LogHex(VMRead(VMCS_GUEST_RIP));
        SerialLogger::Log("\r\n");
        SerialLogger::Log("  Guest RSP: ");
        SerialLogger::LogHex(VMRead(VMCS_GUEST_RSP));
        SerialLogger::Log("\r\n");
        SerialLogger::Log("  Guest CR0: ");
        SerialLogger::LogHex(VMRead(VMCS_GUEST_CR0));
        SerialLogger::Log("\r\n");
        // full 64-bit state for long-mode guests
        static const struct { const char* n; uint32_t f; } kf[] = {
            {"rip", VMCS_GUEST_RIP}, {"rsp", VMCS_GUEST_RSP}, {"rflags", VMCS_GUEST_RFLAGS},
            {"cr3", VMCS_GUEST_CR3}, {"cr4", VMCS_GUEST_CR4}, {"efer", VMCS_GUEST_IA32_EFER},
            {"cs", VMCS_GUEST_CS_SEL}, {"cs_ar", VMCS_GUEST_CS_AR}, {"ss", VMCS_GUEST_SS_SEL},
            {"ss_ar", VMCS_GUEST_SS_AR}, {"gs_base", VMCS_GUEST_GS_BASE},
            {"gdtr", VMCS_GUEST_GDTR_BASE}, {"gdtr_lim", VMCS_GUEST_GDTR_LIMIT},
            {"idtr", VMCS_GUEST_IDTR_BASE}, {"idtr_lim", VMCS_GUEST_IDTR_LIMIT},
            {"tr_ar", VMCS_GUEST_TR_AR}, {"idt_vec_info", 0x4408}, {"idt_vec_err", 0x440A},
            {"exit_int_info", VMCS_EXIT_INT_INFO}, {"entry_ctl", VMCS_ENTRY_CONTROLS},
            {"entry_int_info", VMCS_ENTRY_INT_INFO}, {"intr_state", VMCS_GUEST_INTERRUPTIBILITY},
            {"activity", VMCS_GUEST_ACTIVITY}, {"cr0_shadow", VMCS_CR0_READ_SHADOW},
            {"cr4_shadow", VMCS_CR4_READ_SHADOW},
        };
        for (auto& k : kf) {
            SerialLogger::Log("  ");
            SerialLogger::Log(k.n);
            SerialLogger::Log("=0x");
            SerialLogger::LogHex64(VMRead(k.f));
            SerialLogger::Log("\r\n");
        }
        static const char* gn[16] = {"rax","rcx","rdx","rbx","rsp","rbp","rsi","rdi",
                                     "r8","r9","r10","r11","r12","r13","r14","r15"};
        for (int i = 0; i < 16; i++) {
            if (i == 4) continue;
            SerialLogger::Log("  ");
            SerialLogger::Log(gn[i]);
            SerialLogger::Log("=0x");
            SerialLogger::LogHex64(cpu->regs[i]);
            SerialLogger::Log((i % 4 == 3) ? "\r\n" : "");
        }
        SerialLogger::Log("\r\n");
    } else if (cpu->type == VIRT_AMD_SVM && cpu->vmcb) {
        SerialLogger::Log("  Guest RIP: ");
        SerialLogger::LogHex((uint32_t)cpu->vmcb->rip);
        SerialLogger::Log("\r\n");
        SerialLogger::Log("  Guest RSP: ");
        SerialLogger::LogHex((uint32_t)cpu->vmcb->rsp);
        SerialLogger::Log("\r\n");
        SerialLogger::Log("  Guest CR0: ");
        SerialLogger::LogHex((uint32_t)cpu->vmcb->cr0);
        SerialLogger::Log("\r\n");
    }
}
