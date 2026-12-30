#pragma once
#include <stdint.h>
// the contract between kurono and the hypervisor (DESIGN.md). load.cpp includes
// it on kurono's side, everything else here is ring -1 code.

#define HV_VERSION      1u
#define HV_MAGIC        0x4B485631u              // "KHV1"
#ifndef HV_HOST
#define HV_VA           0xFFFFFFFF80000000ull    // where hyper.bin is linked: pml4 511, pdpt 510
#endif
#define HV_BYTES        0x400000ull              // what it keeps, 2 mb aligned
#define HV_DMA_BYTES    0x800000u                // more for the device tables, where there is vt-d
#define HV_MAX_UNITS    8
#define HV_MAX_RAM      128
#define HV_MAX_PM1      8
struct HvRam { uint64_t base, end; };
// for its own questions: kurono's picture, the soft one, the panel. grows with the screen
#define HV_ASK_BYTES    0xC00000u
#define HV_ASK_MOST     0x2C00000u
static inline uint64_t hv_ask_bytes(uint64_t w, uint64_t h) { const uint64_t n = (w * h * 9 / 2 + (w > h ? w : h) * 208 + 0x260000 + 0x1FFFFF) & ~0x1FFFFFull; return n < HV_ASK_BYTES ? HV_ASK_BYTES : n > HV_ASK_MOST ? HV_ASK_MOST : n; }
#define HV_REC_BYTES    192u                     // the closed record of word, password check and rescue code
#define HV_VM_BYTES     0x1000000u               // for guests: their vmcs pages and second-level tables
#define HV_PIC_BYTES    0xA00000u                // for the pictures of the screen after a death, src/faultscreen

// what load.cpp hands over. read once by the first cpu.
struct HvBoot {
    uint32_t magic;
    uint32_t bytes_struct;
    uint32_t hang_secs;     // no sign of life for that long = dead, 2..120
    uint32_t nunits;        // vt-d units, their register pages in unit[]
    uint64_t phys;          // the region, 2 mb aligned
    uint64_t bytes;
    uint64_t pic_room;      // the last part of it, 0 or HV_PIC_BYTES
    uint64_t ask_room;      // the part before that, 0 or hv_ask_bytes()
    uint64_t vm_room;       // before that one, 0 or HV_VM_BYTES: without it no guests
    uint32_t have;          // HV_HAVE_*, from the loader. wiped on kurono's side after the launch
    uint32_t spec;          // 1: tests pretend the cpu has no safe speculation bits
    uint8_t  key[32], rec[HV_REC_BYTES];
    // how to start kurono again; all 0 = it cannot. copied by the hypervisor at the launch.
    const uint8_t* data;    // a clean copy of what the image has writable
    uint64_t data_phys, data_len;
    const uint8_t* mbi;     // multiboot2 information for the next start
    uint64_t mbi_phys, mbi_len, mbi_digit;
    uint64_t zero_phys, zero_len;       // early page tables and stack: a loader hands them over empty
    uint64_t entry_phys;
    uint64_t unit[HV_MAX_UNITS];
    uint32_t nranges, pad_;
    HvRam    ram[HV_MAX_RAM];       // the firmware's usable ram: only this is lent to guests
    uint16_t pm1_port[HV_MAX_PM1]; uint8_t pm1_off[HV_MAX_PM1]; uint32_t npm1;   // watched pm1 control ports
};
#define HV_HAVE_KEY  1u
#define HV_HAVE_REC  2u
#define HV_HAVE_CHIP 4u     // the key came out of the tpm
#define HV_MAX_DATA 0x40000u
#define HV_MAX_MBI  0x4000u

// calls: number in rax, arguments in rbx, rcx, rdx, answer in rax. ring 0 only.
#define HV_CALL_HELLO   1u    // -> version << 32 | cpus under it
#define HV_CALL_COUNT   2u    // rbx = exit reason (or HV_COUNT_*) -> how often, all cpus
#define HV_CALL_SEAL    3u    // rbx = HV_SEAL_*, rcx = physical start, rdx = length -> 0. once per item, only while one cpu is under it
#define HV_CALL_ALIVE   4u    // the first one arms the watch, -> 1: the screen was painted over, draw it again; rbx = seconds it may be silent now, up to 120, 0 = the usual
#define HV_CALL_NOTE    5u    // 24 bytes of text in rbx, rcx, rdx: why it is about to die
#define HV_CALL_DEAD    6u    // does not come back
#define HV_CALL_SCREEN  7u    // rbx = physical address, rcx = width << 32 | height, rdx = bytes per line | the panel's hz << 32 | the desktop's scale in percent << 48, 32 bit pixels
#define HV_CALL_WHY     8u    // rbx = 0..29 -> 8 bytes of the note of the last death
#define HV_CALL_GATHER  9u    // once, by the boot cpu: puts every other cpu under it -> cpus under it
#define HV_CALL_LEAVE   10u   // the machine is being switched off: silence is no death any more, a crash still is
// devices, where the hypervisor owns vt-d (HV_COUNT_DMA). a device is its 16 bit bus/device/function
#define HV_CALL_DMA_ASSIGN 11u  // rbx = device, rcx = domain. HV_DMA_ASK: -> the domain it is in
#define HV_CALL_DMA_MAP    12u  // rbx = domain | rights << 8 (1 read, 2 write) | pages << 16, rcx = where the device sees it, rdx = memory
#define HV_CALL_DMA_UNMAP  13u  // rbx = domain | pages << 16, rcx = where -> pages that were there
#define HV_CALL_DMA_CLOSE  14u  // rbx = domain without devices: its tables go
#define HV_CALL_DMA_FAULT  15u  // -> 1 << 63 | reason << 32 | device, rdx = address; 0 = nothing was refused
// the screen after a death. each counts once in the life of the machine.
#define HV_CALL_PICTURE 16u     // rbx = a packed place, rcx = bytes, 0 = none: the plain one; rdx = tsc ticks per ms, bit 63: no motion. from then on the user is asked
#define HV_CALL_ROOM    17u     // rbx = memory of kurono's, rcx = bytes: may be used once it is dead
#define HV_CALL_POWER   18u     // rbx = pm1a | pm1b << 16 | their values for "off" << 32, << 40
// the hypervisor's own questions (hv_ask.cpp). no pointers: letters and records travel in rcx, rdx, rsi, rdi, r8..r15.
#define HV_CALL_ASK      19u    // rbx = HvAskWhat | letters << 8 | more were cut << 16 -> HV_SAID_* | ms it took << 32
#define HV_CALL_RECORD   20u    // rbx = 0: is there a new record; 2, 3: its halves; 1: it is on the disk
#define HV_CALL_PASSWORD 21u    // the account's check value: rbx = rounds | letters of the salt << 32, digest, salt. another one than before asks -> HV_SAID_*
// guests beside kurono (hv_guest.cpp). a handle is a number with a generation in it: a freed one never fits again.
#define HV_CALL_VM_CAP     22u  // rbx = one of the vt-x capability msrs -> its value
#define HV_CALL_VM_CREATE  23u  // -> vm
#define HV_CALL_VM_DESTROY 24u  // rbx = vm. its cpus must be gone
#define HV_CALL_CPU_CREATE 25u  // rbx = vm, rcx = physical address of a HvVcpu, rdx = vector that brings kurono's cpus out of a guest -> vcpu
#define HV_CALL_CPU_DESTROY 26u // rbx = vcpu, not while another cpu has it
#define HV_CALL_VM_MAP     27u  // rbx = vm | pages << 32, rcx = guest address | rights (1 read, 2 write, 4 run), rdx = memory. all or nothing, never over something else
#define HV_CALL_VM_UNMAP   28u  // rbx = vm | pages << 32 (0 = only the flush), rcx = guest address | 1: more follow, flush later -> pages that were there
#define HV_CALL_CPU_RUN    29u  // rbx = vcpu, rcx = 1: forget its linear translations -> HV_RUN_*, second = field or error
#define HV_CALL_CPU_PUT    30u  // rbx = vcpu: another cpu may have it now
#define HV_CALL_CPU_READ   31u  // rbx = vcpu: every field into the page
#define HV_RUN_EXIT      0u
#define HV_RUN_REFUSED   1u     // a value ring -1 does not take, second = its index
#define HV_RUN_ELSEWHERE 2u     // another cpu has it
#define HV_RUN_FAILED    3u     // the processor said no, second = its error
#define HV_RUN_BUSY      4u     // another cpu holds the vcpu right now: try again
#define HV_VM_PAGES      512u   // per call
#define HV_MAP_LARGE     8u     // in the rights bits: one 2 mb page, only aligned and 512 pages
#define HV_VMS           4u
#define HV_VCPUS         48u

// what kurono may read and write of a guest cpu, by the vmcs number. everything else in there is ring -1's.
#define HV_FIELDS(X) \
    X(ES_SEL, 0x0800) X(CS_SEL, 0x0802) X(SS_SEL, 0x0804) X(DS_SEL, 0x0806) X(FS_SEL, 0x0808) X(GS_SEL, 0x080A) X(LDTR_SEL, 0x080C) X(TR_SEL, 0x080E) \
    X(ES_LIM, 0x4800) X(CS_LIM, 0x4802) X(SS_LIM, 0x4804) X(DS_LIM, 0x4806) X(FS_LIM, 0x4808) X(GS_LIM, 0x480A) X(LDTR_LIM, 0x480C) X(TR_LIM, 0x480E) \
    X(ES_AR, 0x4814) X(CS_AR, 0x4816) X(SS_AR, 0x4818) X(DS_AR, 0x481A) X(FS_AR, 0x481C) X(GS_AR, 0x481E) X(LDTR_AR, 0x4820) X(TR_AR, 0x4822) \
    X(ES_BASE, 0x6806) X(CS_BASE, 0x6808) X(SS_BASE, 0x680A) X(DS_BASE, 0x680C) X(FS_BASE, 0x680E) X(GS_BASE, 0x6810) X(LDTR_BASE, 0x6812) X(TR_BASE, 0x6814) \
    X(GDTR_BASE, 0x6816) X(IDTR_BASE, 0x6818) X(GDTR_LIM, 0x4810) X(IDTR_LIM, 0x4812) \
    X(CR0, 0x6800) X(CR3, 0x6802) X(CR4, 0x6804) X(EFER, 0x2806) X(DR7, 0x681A) X(RSP, 0x681C) X(RIP, 0x681E) X(RFLAGS, 0x6820) X(PEND_DBG, 0x6822) \
    X(SYSENTER_CS, 0x482A) X(SYSENTER_ESP, 0x6824) X(SYSENTER_EIP, 0x6826) X(INTERRUPTIBILITY, 0x4824) X(ACTIVITY, 0x4826) X(ENTRY_CTL, 0x4012) \
    X(CR0_MASK, 0x6000) X(CR4_MASK, 0x6002) X(CR0_SHADOW, 0x6004) X(CR4_SHADOW, 0x6006) X(PROC, 0x4002) \
    X(ENTRY_INTR, 0x4016) X(ENTRY_ERR, 0x4018) X(ENTRY_LEN, 0x401A) X(TIMER, 0x482E) X(TSC_OFFSET, 0x2010)
// and what it only reads: why the guest stopped
#define HV_EXIT_FIELDS(X) \
    X(REASON, 0x4402) X(QUAL, 0x6400) X(INTR, 0x4404) X(INTR_ERR, 0x4406) X(VECT, 0x4408) X(VECT_ERR, 0x440A) X(LEN, 0x440C) X(INFO, 0x440E) X(GPA, 0x2400)
#define X(n, e) VF_##n,
enum HvField { HV_FIELDS(X) VF_COUNT };
#undef X
#define X(n, e) VX_##n,
enum HvExitField { HV_EXIT_FIELDS(X) VX_COUNT };
#undef X
static_assert(VF_COUNT <= 64, "one bit each");
#define VF_BIT(n) (1ull << VF_##n)
// one page per guest cpu in kurono's memory. ring -1 reads it once per run into its own and uses only that.
struct HvVcpu {
    uint64_t dirty;         // in: which of f kurono changed
    uint64_t valid;         // out: which of f are the guest's now, HV_CALL_CPU_READ brings the rest
    uint64_t r[16];         // in the cpu's numbering; 4 is empty, rsp is a field
    uint64_t cr2;
    uint64_t msr[6];        // kernel gs, star, lstar, cstar, sfmask, tsc_aux
    uint64_t f[64], x[16];
    uint64_t kurono[4];     // not looked at
};
static_assert(sizeof(HvVcpu) <= 4096, "one page");

#define HV_SAID_YES      1u
#define HV_SAID_NO       2u
#define HV_SAID_NOBODY   3u     // no key for a minute
#define HV_SAID_CANNOT   4u     // no keyboard, picture or password it knows: kurono asks itself
#define HV_SAID_BUSY     5u     // another cpu asks
#define HV_SAID_REFUSED  6u     // too many without a yes: nothing was shown
#define HV_SAID_SET      7u     // the setup tiles: there is a word now, later, not possible
#define HV_SAID_SKIPPED  8u
#define HV_SAID_FAILED   9u
#define HV_DMA_NONE     0u      // reaches nothing
#define HV_DMA_ALL      1u      // what kurono itself reaches
#define HV_DOMAINS      16u     // 2..15 are kurono's to fill
#define HV_DMA_ASK      0xFFFFu
#define HV_DMA_RUN      512u    // pages per call
#define HV_BAD_CALL     0xFFFFFFFFFFFFFFFFull

#define HV_SEAL_CODE    1u    // may run, never change
#define HV_SEAL_CONST   2u    // may be read, nothing else
#define HV_SEAL_IDT     3u    // same
#define HV_SEAL_BOOT    4u    // the start code at 1 mb: as code
#define HV_SEAL_CLOSE   5u    // put them all in force; no more after that

#define HV_COUNT_CYCLES     0x100u    // tsc cycles spent inside the hypervisor
#define HV_COUNT_TOUCHES    0x101u    // accesses to its own memory
#define HV_COUNT_MTRR       0x102u    // ignored mtrr writes
#define HV_COUNT_NMI        0x103u    // nmis that came while it ran
#define HV_COUNT_REFUSED    0x104u    // writes to sealed memory, protections switched off

#define HV_COUNT_BACK       0x105u    // how often kurono was started again
#define HV_COUNT_KIND       0x106u    // how it died last: 1 triple fault, 2 hang, 3 it said so

#define HV_COUNT_SILENCE    0x107u    // the longest silence so far, in ticks of about a second
#define HV_COUNT_OUTSIDE    0x108u    // cpus that answered but could not be taken

#define HV_COUNT_DMA        0x109u    // vt-d units it owns, 0 = devices are not kept out
#define HV_COUNT_DMA_LEVELS 0x10Au    // 4 or 3 levels: 48 or 39 bit for a device

#define HV_COUNT_CHOICE     0x10Bu    // what the user chose after the last death: 1 restore, 2 rebuild
#define HV_COUNT_SPARES     0x10Cu    // spare driver bits: 1 wi-fi, 2 touchpad, 4 keyboard, 8 graphics
#define HV_COUNT_FROZEN     0x10Du    // ms kurono stood still so far: its clock is that much behind
#define HV_COUNT_HAS        0x10Eu    // 1 word, 2 password, 4 rescue code, 8 a keyboard, 16 a key from the loader, 32 out of the tpm
#define HV_COUNT_SPEED      0x10Fu    // the last question, in 0.1 ms, 16 bits each: until the first picture, until it stood, from the last key to going on, stopping the cpus
#define HV_COUNT_WATER      0x110u    // the tiles' motion, 16 bits each: a picture's cost and the dearest one in 0.01 ms, pictures a second, how many

#define HV_COUNT_GUEST_EXITS 0x111u   // of all guests
#define HV_COUNT_GUEST_PAGES 0x112u   // pages of the guests' room in use
#define HV_COUNT_GUESTS      0x113u   // vms | vcpus << 32
#define HV_COUNT_SPEC        0x114u   // speculation bits: 1 rdcl safe, 2 mds safe, 4 itlb safe, 8 ibpb, 16 l1d flush, 32 md clear, 64 ibrs, 128 bhi safe
#define HV_COUNT_L1D         0x115u   // l1d flushes before and after a guest
#define HV_COUNT_IBPB        0x116u   // ibpb when the guest changed
#define HV_COUNT_BUFFERS     0x117u   // cpu buffers cleared around a guest
#define HV_COUNT_CPU_BASE    0x200u   // + cpu << 8 | exit reason: that cpu's exit count (test diagnostic)

// why a cpu did not go under it (hv_entry's return value)
enum HvErr {
    HVE_OK = 0,
    HVE_BOOT = 1,           // bad hand-over
    HVE_NO_VMX = 2,
    HVE_LOCKED = 3,         // firmware switched vt-x off
    HVE_CTLS = 4,           // the cpu lacks a needed control
    HVE_EPT = 5,            // no 1 gb ept pages
    HVE_MEM = 6,
    HVE_VMXON = 7,
    HVE_VMCS = 8,
    HVE_LAUNCH = 0x100      // + the vm instruction error
};
