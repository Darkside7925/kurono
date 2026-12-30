#pragma once
#include "../kernel/types.h"

//  interruptframe - matches the layout pushed by isr_stubs.asm
//  isr_common pushes: cr2, r15-r8, rbp, rdi, rsi, rdx, rcx, rbx, rax,
//                     then vector + error_code were pushed by the stub,
//                     and rip, cs, rflags, rsp, ss were pushed by the cpu.
struct InterruptFrame {
    uint64_t cr2;
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t vector;
    uint64_t error_code;
    uint64_t rip;
    uint64_t cs;
    uint64_t rflags;
    uint64_t rsp;
    uint64_t ss;
} __attribute__((packed));

constexpr uint16_t GDT_KERNEL_CODE_SELECTOR = 0x08;
constexpr uint16_t GDT_KERNEL_DATA_SELECTOR = 0x10;
constexpr uint16_t GDT_USER_DATA_SELECTOR   = 0x18;
constexpr uint16_t GDT_USER_CODE_SELECTOR   = 0x20;
constexpr uint16_t GDT_TSS_SELECTOR         = 0x28;

//  hardware abstraction layer
//  idt (256 entries), pic 8259a remapping, exception handlers, io ports
class HAL {
public:
    typedef void (*SystemCallHandler)(InterruptFrame*);
    static void Init();

    static void EnableInterrupts();
    static void DisableInterrupts();
    static void Halt();
    static void WaitForInterrupt();
    [[noreturn]] static void EnterUserMode(uint64_t rip, uint64_t rsp);

    static void EnableIRQ(uint8_t irq);   // unmask a specific irq line (0-15)
    static void DisableIRQ(uint8_t irq);  // mask a specific irq line
    static void SendEOI(uint8_t irq);     // send end-of-interrupt
    // kurono.straytest=1: raise each stray-vector case once on this cpu (int 0xa9,
    // a self ipi on 0xa9, int 4, the 8259 on vector base 0) and check the tick
    // survives. needs interrupts on (a kernel proc).
    static void StrayVectorSelfTest();

    typedef void (*IRQHandler)(InterruptFrame*);
    static void RegisterIRQHandler(uint8_t irq, IRQHandler handler);  // irq 0-15
    static void RegisterSystemCallHandler(SystemCallHandler handler);
    static void SetKernelStack(uint64_t rsp0);

    // bring an application processor's cpu state up to par with the bsp: its own
    // gdt + tss (so faults / int 0x80 don't share one rsp0 stack), the shared
    // idt, and the per-core SYSCALL msrs. called from ap_entry.
    static void SetupAPCpuState();

    // Configure MSRs for the x86_64 SYSCALL/SYSRET fast path.
    // Must be called once after GDT is loaded.  Enables EFER.SCE,
    // programs STAR/LSTAR/SFMASK, and points the LSTAR handler at
    // syscall_entry_x64 (defined in src/hal/syscall_entry.asm).
    static void InitSyscallMSRs();

    static void Reboot();

    // soft power-off: acpi s5, then emulator/acpi poweroff ports, then the efi
    // runtime reset service, then halt. does not return on success.
    [[noreturn]] static void PowerOff();

    // this holds the registers and numbers for acpi s3 (system/suspend.cpp).
    struct AcpiSleep {
        uint16_t cnt_a, cnt_b, evt_a, evt_b, gpe0, gpe1, smi_cmd, cnt_was;
        uint8_t  evt_len, gpe0_len, gpe1_len, gpe1_base, acpi_enable, typ_a, typ_b;
        uint64_t facs;
    };
    static bool GetAcpiSleep(AcpiSleep* out);
    static void AcpiTakeOver();   // smi_cmd = acpi_enable, once, before the keyboard

    // acpi fadt reset register (the method linux tries first on modern intel
    // laptops). returns false when the fadt has no usable reset register or
    // the write did not take.
    static bool AcpiReset();

    // acpi s5 soft off through pm1a_cnt_blk + \_S5. returns false when the
    // tables cannot be parsed or the write did not take.
    static bool AcpiPowerOff();
    // its two registers and the values for off, for src/hyper
    static bool GetAcpiOff(uint16_t* pm1a, uint16_t* pm1b, uint8_t* typa, uint8_t* typb);
    // pm1 control ports always, and the _S5 sleep type when the dsdt names one
    static bool GetAcpiPm1(uint16_t* pm1a, uint16_t* pm1b, uint8_t* offa, uint8_t* offb);

    // the panic path's reset: acpi reset register, port reset, keyboard pulse, then triple
    // fault. each step is logged and flushed first, and the skip mask
    // kurono.panic.noacpi / nocf9 / nokbd lets qemu show fallbacks.
    [[noreturn]] static void PanicReset();
    static void SetPanicResetSkip(uint32_t mask);

    // efi runtime ResetSystem (type: 1 warm reset, 2 cold reset, 3 shutdown).
    // returns false when the boot did not hand us a system table.
    static bool EfiReset(uint32_t type);

    // efi runtime variable services for the shared boot entry. the functions return
    // false when this boot was not loaded by efi or the call failed, and attr uses
    // the spec's variable flags.
    static bool EfiSetVariable(const uint16_t* name, const uint8_t guid[16],
                               uint32_t attr, uint64_t len, const void* data);
    static uint64_t EfiGetVariableStatus(const uint16_t* name, const uint8_t guid[16],
                                         uint32_t* attr, uint64_t* len, void* data);
    static bool EfiGetVariable(const uint16_t* name, const uint8_t guid[16],
                               uint32_t* attr, uint64_t* len, void* data);

    // arm the acpi power button fixed event and poll its status. the button
    // must be serviced even on machines whose sci line this kernel does not
    // route, so callers poll instead of relying on an irq.
    static bool AcpiPowerButtonInit();
    static bool AcpiPowerButtonPressed();
    static uint16_t AcpiPowerButtonStatus();

    static void    OutByte(uint16_t port, uint8_t  value);
    static uint8_t InByte(uint16_t port);
    static void    OutWord(uint16_t port, uint16_t value);
    static uint16_t InWord(uint16_t port);
    static void    OutLong(uint16_t port, uint32_t value);
    static uint32_t InLong(uint16_t port);
    static void    IOWait();

    static void MemoryBarrier();

    static volatile uint64_t pit_ticks;
    static volatile bool     irq_fired[16];
    static IRQHandler irq_handlers[16];

private:
    static void InitGDT();
    static void InitIDT();
    static void InitPIC();
};

// per-cpu scheduler accounting: busy and total milliseconds, split by the
// ring the timer interrupted. read by /proc/stat and /proc/<pid>/stat.
// per-cpu accounting slots: every cpu Kurono brings up (SMP_MAX_CPUS).
constexpr int HAL_CPU_SLOTS = 32;
extern volatile uint64_t g_cpu_busy_ticks[HAL_CPU_SLOTS];
extern volatile uint64_t g_cpu_total_ms[HAL_CPU_SLOTS];
extern volatile uint64_t g_cpu_user_ms[HAL_CPU_SLOTS];
extern volatile uint64_t g_cpu_sys_ms[HAL_CPU_SLOTS];
extern volatile uint64_t g_cpu_kernel_ms[HAL_CPU_SLOTS];
uint64_t hal_pid_busy_ms(uint32_t pid);
void     hal_pid_cpu_ms(uint32_t pid, uint64_t* user_ms, uint64_t* sys_ms, uint64_t* total_ms);
void     hal_pid_cpu_forget(uint32_t pid);
uint64_t hal_kernel_cpu_ms();
// end of file.
