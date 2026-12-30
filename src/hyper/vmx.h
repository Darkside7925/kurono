#pragma once
// vmcs fields, exit reasons and msrs the hypervisor uses (intel sdm vol. 3, app. b and c).

enum : uint32_t {
    F_VPID = 0x0000,
    F_G_ES_SEL = 0x0800,        // es cs ss ds fs gs ldtr tr, 2 apart
    F_G_CS_SEL = 0x0802, F_G_SS_SEL = 0x0804, F_G_LDTR_SEL = 0x080C, F_G_TR_SEL = 0x080E,
    F_H_ES_SEL = 0x0C00, F_H_CS_SEL = 0x0C02, F_H_SS_SEL = 0x0C04, F_H_DS_SEL = 0x0C06,
    F_H_FS_SEL = 0x0C08, F_H_GS_SEL = 0x0C0A, F_H_TR_SEL = 0x0C0C,
    F_IO_A = 0x2000, F_IO_B = 0x2002, F_MSR_BITMAP = 0x2004, F_TSC_OFFSET = 0x2010, F_EPTP = 0x201A, F_XSS_BITMAP = 0x202C,
    F_GPA = 0x2400,
    F_LINK = 0x2800, F_G_DEBUGCTL = 0x2802, F_G_PAT = 0x2804, F_G_EFER = 0x2806,
    F_H_PAT = 0x2C00, F_H_EFER = 0x2C02,
    F_PIN = 0x4000, F_PROC = 0x4002, F_EXC_BITMAP = 0x4004, F_PF_MASK = 0x4006, F_PF_MATCH = 0x4008,
    F_CR3_TARGETS = 0x400A, F_EXIT_CTL = 0x400C, F_EXIT_ST_N = 0x400E, F_EXIT_LD_N = 0x4010,
    F_ENTRY_CTL = 0x4012, F_ENTRY_LD_N = 0x4014, F_ENTRY_INTR = 0x4016, F_ENTRY_ERR = 0x4018,
    F_ENTRY_LEN = 0x401A, F_PROC2 = 0x401E,
    F_INSTR_ERR = 0x4400, F_REASON = 0x4402, F_EXIT_INTR = 0x4404, F_EXIT_INTR_ERR = 0x4406, F_VECT_INFO = 0x4408,
    F_INSTR_LEN = 0x440C,
    F_G_ES_LIM = 0x4800, F_G_CS_LIM = 0x4802, F_G_LDTR_LIM = 0x480C, F_G_TR_LIM = 0x480E,
    F_G_GDTR_LIM = 0x4810, F_G_IDTR_LIM = 0x4812,
    F_G_ES_AR = 0x4814, F_G_CS_AR = 0x4816, F_G_SS_AR = 0x4818, F_G_LDTR_AR = 0x4820, F_G_TR_AR = 0x4822,
    F_G_TIMER = 0x482E,
    F_G_INTERRUPTIBILITY = 0x4824, F_G_ACTIVITY = 0x4826, F_G_SYSENTER_CS = 0x482A,
    F_H_SYSENTER_CS = 0x4C00,
    F_CR0_MASK = 0x6000, F_CR4_MASK = 0x6002, F_CR0_SHADOW = 0x6004, F_CR4_SHADOW = 0x6006,
    F_QUAL = 0x6400, F_LINEAR = 0x640A,
    F_G_CR0 = 0x6800, F_G_CR3 = 0x6802, F_G_CR4 = 0x6804,
    F_G_ES_BASE = 0x6806, F_G_CS_BASE = 0x6808, F_G_FS_BASE = 0x680E, F_G_GS_BASE = 0x6810,
    F_G_LDTR_BASE = 0x6812, F_G_TR_BASE = 0x6814, F_G_GDTR_BASE = 0x6816, F_G_IDTR_BASE = 0x6818,
    F_G_DR7 = 0x681A, F_G_RSP = 0x681C, F_G_RIP = 0x681E, F_G_RFLAGS = 0x6820, F_G_PEND_DBG = 0x6822,
    F_G_SYSENTER_ESP = 0x6824, F_G_SYSENTER_EIP = 0x6826,
    F_H_CR0 = 0x6C00, F_H_CR3 = 0x6C02, F_H_CR4 = 0x6C04, F_H_FS_BASE = 0x6C06, F_H_GS_BASE = 0x6C08,
    F_H_TR_BASE = 0x6C0A, F_H_GDTR_BASE = 0x6C0C, F_H_IDTR_BASE = 0x6C0E,
    F_H_SYSENTER_ESP = 0x6C10, F_H_SYSENTER_EIP = 0x6C12, F_H_RSP = 0x6C14, F_H_RIP = 0x6C16
};

enum : uint32_t {
    X_NMI = 0, X_NMI_WINDOW = 8, X_TIMER = 52,
    X_TRIPLE = 2, X_INIT = 3, X_SIPI = 4, X_CPUID = 10, X_GETSEC = 11, X_INVD = 13, X_RDPMC = 15, X_VMCALL = 18,
    X_VMX_FIRST = 19, X_VMX_LAST = 27, X_CR = 28, X_IO = 30, X_RDMSR = 31, X_WRMSR = 32,
    X_MWAIT = 36, X_MONITOR = 39,
    X_EPT = 48, X_EPT_MISCONFIG = 49, X_INVEPT = 50, X_PREEMPT = 52, X_INVVPID = 53, X_WBINVD = 54, X_XSETBV = 55,
    X_SEAMCALL = 76, X_TDCALL = 77,
    X_MAX = 80
};

enum : uint32_t {
    MSR_FEATURE_CONTROL = 0x3A, MSR_MTRRCAP = 0xFE,
    MSR_SYSENTER_CS = 0x174, MSR_SYSENTER_ESP = 0x175, MSR_SYSENTER_EIP = 0x176,
    MSR_DEBUGCTL = 0x1D9, MSR_MTRR_PHYS0 = 0x200, MSR_MTRR_FIX64K = 0x250, MSR_MTRR_FIX16K = 0x258,
    MSR_MTRR_FIX4K = 0x268, MSR_PAT = 0x277, MSR_MTRR_DEF = 0x2FF,
    MSR_VMX_BASIC = 0x480, MSR_VMX_MISC = 0x485, MSR_VMX_CR0_FIXED0 = 0x486, MSR_VMX_CR0_FIXED1 = 0x487,
    MSR_VMX_CR4_FIXED0 = 0x488, MSR_VMX_CR4_FIXED1 = 0x489, MSR_VMX_PROC2 = 0x48B,
    MSR_VMX_EPT_CAP = 0x48C, MSR_VMX_TRUE_PIN = 0x48D, MSR_VMX_TRUE_PROC = 0x48E,
    MSR_VMX_TRUE_EXIT = 0x48F, MSR_VMX_TRUE_ENTRY = 0x490, MSR_VMX_LAST = 0x493,
    MSR_EFER = 0xC0000080, MSR_LSTAR = 0xC0000082, MSR_CSTAR = 0xC0000083, MSR_SFMASK = 0xC0000084, MSR_APIC_BASE = 0x1B, MSR_XSS = 0xDA0, MSR_RTIT_CTL = 0x570,
    MSR_PERF_GLOBAL = 0x38F, MSR_TME_ACTIVATE = 0x982, MSR_KERNEL_GS = 0xC0000102, MSR_FS_BASE = 0xC0000100, MSR_GS_BASE = 0xC0000101
};

#define CR0_NE    (1ull << 5)
#define CR0_WP    (1ull << 16)
#define CR0_PG    (1ull << 31)
#define CR4_PAE   (1ull << 5)
#define CR4_MCE   (1ull << 6)
#define CR4_PCIDE (1ull << 17)
#define CR4_CET   (1ull << 23)
#define CR4_VMXE  (1ull << 13)
#define CR4_OSXSAVE (1ull << 18)
#define CR4_PKE   (1ull << 22)
#define CR4_UMIP  (1ull << 11)
#define CR4_SMEP  (1ull << 20)
#define CR4_SMAP  (1ull << 21)
// protections: once a cpu has one on, it stays on
#define CR0_STICKY (CR0_WP | CR0_PG | 1ull)
#define CR4_STICKY (CR4_UMIP | CR4_SMEP | CR4_SMAP)
#define EFER_NXE  (1ull << 11)
#define EFER_LME  (1ull << 8)
#define EFER_LMA  (1ull << 10)

#define PIN_NMI          (1u << 3)
#define PIN_VNMI         (1u << 5)
#define PIN_TIMER        (1u << 6)
#define PROC_MWAIT       (1u << 10)
#define PROC_RDPMC       (1u << 11)
#define PROC_MONITOR     (1u << 29)
#define PROC_TSC_OFFSET  (1u << 3)
#define PROC_IO_BITMAPS  (1u << 25)
#define PROC_NMI_WINDOW  (1u << 22)
#define PROC_MSR_BITMAP  (1u << 28)
#define PROC_SECONDARY   (1u << 31)
#define PROC2_EPT        (1u << 1)
#define PROC2_RDTSCP     (1u << 3)
#define PROC2_VPID       (1u << 5)
#define PROC2_UNRESTR    (1u << 7)
#define PROC2_INVPCID    (1u << 12)
#define PROC2_XSAVES     (1u << 20)
#define PROC2_USER_WAIT  (1u << 26)
#define PROC2_WBINVD     (1u << 6)
#define EXIT_SAVE_DBG    (1u << 2)
#define EXIT_HOST64      (1u << 9)
#define EXIT_SAVE_PAT    (1u << 18)
#define EXIT_LOAD_PAT    (1u << 19)
#define EXIT_SAVE_EFER   (1u << 20)
#define EXIT_LOAD_EFER   (1u << 21)
#define EXIT_SAVE_TIMER  (1u << 22)
#define ENTRY_LOAD_DBG   (1u << 2)
#define ENTRY_IA32E      (1u << 9)
#define ENTRY_LOAD_PAT   (1u << 14)
#define ENTRY_LOAD_EFER  (1u << 15)

// #DB, #AC and #MC are intercepted: a guest kernel cannot hide in their delivery loop
#define EXC_INTERCEPT ((1u << 1) | (1u << 17) | (1u << 18))
#define INTR_VALID   (1u << 31)
#define INTR_ERRCODE (1u << 11)
#define INTR_NMI     (2u << 8)
#define INTR_HWEXC   (3u << 8)
