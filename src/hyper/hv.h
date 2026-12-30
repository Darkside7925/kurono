#pragma once
#include <stdint.h>
#include "hyper.h"
#include "vmx.h"
// inside of the hypervisor.

#define HV_MAX_CPUS 64
#define HV_TRAMP 0x7000u         // below 1 mb, kurono keeps that part out of its pool

// guest registers as hv_exit_entry pushes them, in the cpu's own numbering;
// slot 4 (rsp) is empty, the vmcs holds that one.
struct HvRegs { uint64_t r[16]; };
enum { RAX, RCX, RDX, RBX, RSP_, RBP, RSI, RDI };

// the page above a cpu's stack.
struct HvCpu {
    HvCpu*   self;
    uint32_t index;
    volatile uint32_t nmi_pending;
    volatile uint32_t parked, waiting, leaving;     // stopped; waiting for a SIPI; on the way out of a stop
    // nmis of the hypervisor's own: sent to it, seen by it, and how many were sent when all stood
    // still. two can arrive as one, so what is missing then never comes any more. late: it stood
    // still inside the nmi handler, one more may have waited behind that and comes now.
    volatile uint32_t nmi_sent, nmi_settled; uint32_t nmi_got; bool nmi_late;
    uint64_t tsc;                   // the offset of kurono's clock on this cpu
    uint64_t vmxon_pa, vmcs_pa;
    // guests: the one whose vmcs this cpu holds, 1 + index; set while a guest is about to run or runs; its
    // system call msrs are in the cpu and kurono's in here; the vms' flushes this cpu has seen
    uint32_t vcpu, apic; volatile uint32_t in_guest; bool swapped; uint64_t own_msr[6], seen[HV_VMS], guest_exits;
    uint64_t spec_tag, l1d_flushes, ibpbs, buffers;     // who ran last, what was cleared
    uint64_t keep_msr[3]; bool keep_ok[3];              // kurono's fixed lstAR, cstar, sfmask
    uint64_t cut_event; uint32_t cut_err, cut_len; bool cut_valid;   // an event cut off by an exception
    uint64_t count[X_MAX];
    uint64_t cycles, touches, mtrr, nmis, refused;
    uint64_t gdt[5];
    uint8_t  tss[104] __attribute__((aligned(16)));
};

enum { HV_DEATH_TRIPLE = 1, HV_DEATH_HANG = 2, HV_DEATH_TOLD = 3, HV_DEATH_HYPER = 4 };
struct HvDeath { uint32_t kind, cpu, lost; uint64_t rip, rsp, cr2, cr3; };
struct HvImage { const uint8_t* data; const uint8_t* mbi; uint64_t data_phys, mbi_phys, mbi_digit, zero_phys, zero_len, entry_phys; uint32_t data_len, mbi_len; };
#define HV_BOOT_SECS 120
#define HV_TICK_TSC 3000000000ull      // the "second" everything here counts in: 0.6 to 1.5 real ones
struct HvScreen { uint64_t phys; uint32_t w, h, pitch; };

// all physical memory below 512 gb as the hypervisor sees it, and once more write-combining
#define HV_PHYS_VA 0xFFFF800000000000ull
#ifndef HV_HOST        // tools/hyper/water.sh draws into ordinary memory
#define HV_FB_VA   0xFFFF808000000000ull
#endif
#define HV_PHYS_TOP (1ull << 39)
static inline void* hv_phys(uint64_t pa) { return (void*)(HV_PHYS_VA + pa); }

struct HvShared {
    uint64_t phys, bytes;           // the region
    volatile uint64_t next_page;    // offset of the next free page
    uint64_t host_cr3, eptp, msr_bitmap;
    volatile uint32_t cpus;         // under it
    volatile uint32_t slots;
    uint32_t pin, proc, proc2, exit, entry, spec;
    bool     spec_ibrs, spec_bhi;
    HvCpu*   cpu[HV_MAX_CPUS];
    struct { uint64_t pa, len; bool done; } seal[HV_SEAL_CLOSE];   // by HV_SEAL_*, len 0 = not sealed
    uint64_t idt_va;                // where the sealed idt is seen by kurono
    bool     closed;                // no more seals
    volatile uint32_t dead;         // number + 1 of the cpu that deals with it
    volatile uint32_t armed, quiet; // the watch is on, timer ticks since the last sign of life
    uint32_t hang_secs, timer;      // timer: about a second in the cpu's own unit
    HvDeath  death;
    HvScreen screen;
    char     note[241], last_note[241];
    HvImage  image;
    volatile uint32_t phase;        // 1: every stopped cpu lets go for a new start
    uint32_t limit;                 // ticks of silence allowed now
    uint32_t seconds, back, back_at[3];
    volatile uint32_t outside, longest, off, gathered;
    uint64_t vm_at, vm_len, mem_top;    // the guests' room as an offset, and where kurono's memory ends
    uint64_t unit[HV_MAX_UNITS]; uint32_t nunits;   // vt-d register pages
    HvRam    ram[HV_MAX_RAM]; uint32_t nram;        // the firmware's ram, from the loader
    uint16_t pm1_port[HV_MAX_PM1]; uint8_t pm1_off[HV_MAX_PM1]; uint32_t npm1;   // watched pm1 control ports
    uint64_t pic_room, room, room_len, power, tsc_ms; uint32_t still, pic_len, choices, choice;     // hv_screen.cpp
    // questions: number + 1 of the cpu that asks, all others wait; Ctrl+Alt+Del was pressed; there is a keyboard
    volatile uint32_t hold, attention; bool keys;
    volatile uint32_t screen_busy, password_busy;   // one at a time
    uint64_t top, ask_room;         // offset of the first byte that is not for pages; what lies there for questions
    uint64_t io_a, io_b, tsc_off, frozen, asked_at; uint16_t speed[4], water[4]; uint32_t hz, beat, scale;       // scale: of the desktop, percent
    volatile uint32_t painted;      // the tiles were on the screen, kurono has to draw it again
    uint64_t ap_cr3;                // the host tables plus a low identity map, for the way up from real mode
};
extern HvShared g_hv;

static inline uint64_t rdmsr(uint32_t m) { uint32_t a, d; asm volatile("rdmsr" : "=a"(a), "=d"(d) : "c"(m)); return ((uint64_t)d << 32) | a; }
static inline void wrmsr(uint32_t m, uint64_t v) { asm volatile("wrmsr" :: "c"(m), "a"((uint32_t)v), "d"((uint32_t)(v >> 32))); }
static inline uint64_t rdtsc() { uint32_t a, d; asm volatile("rdtsc" : "=a"(a), "=d"(d)); return ((uint64_t)d << 32) | a; }
static inline void cpuid(uint32_t l, uint32_t s, uint32_t* a, uint32_t* b, uint32_t* c, uint32_t* d) {
    asm volatile("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d) : "a"(l), "c"(s));
}
static inline uint64_t read_cr0() { uint64_t v; asm volatile("mov %%cr0,%0" : "=r"(v)); return v; }
static inline uint64_t read_cr3() { uint64_t v; asm volatile("mov %%cr3,%0" : "=r"(v)); return v; }
#ifdef HV_HOST
static inline uint64_t read_cr4() { return 1u << 9; }
static inline void write_cr4(uint64_t) {}
#else
static inline uint64_t read_cr4() { uint64_t v; asm volatile("mov %%cr4,%0" : "=r"(v)); return v; }
static inline void write_cr0(uint64_t v) { asm volatile("mov %0,%%cr0" :: "r"(v) : "memory"); }
static inline void write_cr4(uint64_t v) { asm volatile("mov %0,%%cr4" :: "r"(v) : "memory"); }
#endif
static inline void outb(uint16_t p, uint8_t v) { asm volatile("outb %0,%1" :: "a"(v), "Nd"(p)); }
static inline uint8_t inb(uint16_t p) { uint8_t v; asm volatile("inb %1,%0" : "=a"(v) : "Nd"(p)); return v; }

static inline void outl(uint16_t p, uint32_t v) { asm volatile("outl %0,%1" :: "a"(v), "Nd"(p)); }
static inline uint32_t inl(uint16_t p) { uint32_t v; asm volatile("inl %1,%0" : "=a"(v) : "Nd"(p)); return v; }

static inline uint64_t vmread(uint32_t f) { uint64_t v = 0; asm volatile("vmread %1,%0" : "=rm"(v) : "r"((uint64_t)f) : "cc"); return v; }
static inline bool vmwrite(uint32_t f, uint64_t v) { uint8_t bad; asm volatile("vmwrite %2,%1; setna %0" : "=qm"(bad) : "r"((uint64_t)f), "rm"(v) : "cc"); return !bad; }

extern "C" {
    extern uint8_t hv_text_end[], hv_rodata_end[], hv_image_end[];
    void hv_exit_entry();
    // 0 = the guest stopped, 1 = it never ran. rsp: what the vmcs holds as ours
    int hv_guest_enter(uint64_t* r, uint64_t launch, uint64_t* rsp);
    void hv_guest_exit();
    [[noreturn]] void hv_go(HvCpu* c);  // into the guest with the registers below c, stack empty
    extern uint64_t hv_trap_stubs[32];
    extern uint8_t hv_tramp[], hv_tramp_end[], hv_tramp_cr3[];
    extern uint8_t hv_ap_stack_top[];
    extern uint64_t hv_ap_cr3;
    // these survive a #gp: 0 = done, 1 = the cpu refused
    int hv_rdmsr_safe(uint32_t msr, uint64_t* out);
    int hv_wrmsr_safe(uint32_t msr, uint64_t v);
    int hv_xsetbv_safe(uint32_t reg, uint64_t v);
    extern uint8_t hv_ex_rdmsr[], hv_ex_wrmsr[], hv_ex_xsetbv[], hv_ex_fail[];
}

static inline uint64_t hv_pa(const void* va) { return (uint64_t)va - HV_VA + g_hv.phys; }
uint64_t hv_seal(uint64_t what, uint64_t pa, uint64_t len);             // 0 or HV_BAD_CALL
uint64_t hv_take_page(uint64_t** va);
uint64_t* hv_table_va(uint64_t pa);
void hv_flush_ept();
void hv_wait_ms(uint32_t ms);
uint32_t hv_gather();
uint32_t hv_dma_on();
uint32_t hv_dma_units();
uint32_t hv_dma_levels();
void hv_dma_ept_changed();
void hv_dma_fresh();
uint64_t hv_dma_assign(uint64_t rid, uint64_t d);
uint64_t hv_dma_map(uint64_t what, uint64_t iova, uint64_t pa);
uint64_t hv_dma_unmap(uint64_t what, uint64_t iova);
uint64_t hv_dma_close(uint64_t d);
uint64_t hv_dma_fault(uint64_t* addr);
void hv_ipi_others(uint32_t cmd);
void hv_ipi_to(uint32_t apic, uint32_t vector);
bool hv_ours(uint64_t pa, uint64_t len);                                // ring -1's memory, sealed memory, the vt-d registers
int  hv_memory_type(uint64_t pa, uint64_t len);                         // by the mtrrs, -1 = not the same everywhere
bool hv_stop_wanted(const HvCpu* c);                                    // somebody waits for this cpu
void hv_host_state(HvCpu* c);
void hv_guest_reset(uint32_t cpu);                                      // INIT hit a cpu inside a guest
uint64_t hv_guest_call(HvCpu* c, HvRegs* r);
uint64_t hv_guest_count(uint64_t what);
void hv_guest_leave(HvCpu* c);                                          // the cpu lets go of guests, kurono's vmcs is back
void hv_guest_fresh();                                                  // kurono died: there are no guests any more
void hv_load_idt();
static inline HvCpu* this_cpu() { HvCpu* c; asm volatile("mov %%gs:0,%0" : "=r"(c)); return c; }
extern const uint8_t hv_twelve[12];                                     // the registers that carry letters
bool hv_keys_on();
void hv_keys_tick();
void hv_keys_fresh();                                                   // kurono starts again
void hv_port(HvRegs* r);
bool hv_pm1(bool write, uint16_t port, uint32_t size, uint64_t* v);   // true: handled here
void hv_advance();                                                      // kurono's instruction is done
void hv_bad_guest();                                                    // or refused, #gp
void hv_record_start(const HvBoot* b);
uint64_t hv_record_call(HvRegs* r);
uint64_t hv_password_call(const HvRegs* r);
void hv_password_take();
uint32_t hv_spares();
uint32_t hv_has();
uint64_t hv_ask(HvCpu* c, const HvRegs* r);
uint64_t hv_password(HvCpu* c, const HvRegs* r);
void hv_attention(HvCpu* c);
bool hv_hold_here(HvCpu* c);                                            // true: it did stand still
void hv_forget_cache();                                                 // for cpus that leak their first cache past the ept
uint32_t hv_stop_devices();
uint64_t hv_picture(uint64_t pa, uint64_t len, uint64_t tsc_ms);
uint64_t hv_room(uint64_t pa, uint64_t len);
uint64_t hv_power(uint64_t v);
void hv_lend_a_hand();
void hv_lend_water();
void hv_draw_broke();
[[noreturn]] void hv_ask(HvCpu* c, bool back);
uint32_t hv_others_running(const HvCpu* me, bool parked_too);
bool hv_may_come_back();
[[noreturn]] void hv_come_back(HvCpu* c);
void hv_guest_init_state(HvRegs* r);                                    // state after INIT, waiting for SIPI
void hv_say(const char* what, uint64_t a, uint64_t b);                  // serial line
[[noreturn]] void hv_reset();
[[noreturn]] void hv_kurono_died(HvCpu* c, uint32_t kind);
[[noreturn]] void hv_park(HvCpu* c);
[[noreturn]] void hv_dead(const char* why, uint64_t a, uint64_t b);     // a bug in here, or nothing left to save
void hv_idt_fill(uint64_t* idt);
