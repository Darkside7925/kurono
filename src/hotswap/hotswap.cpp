#include "hotswap.h"
#include "hold.h"
#include "mbi.h"
#include "../hyper/load.h"
#include "../kernel/pmm.h"
#include "../kernel/heap.h"
#include "../kernel/kimage.h"
#include "../kernel/kcrash.h"
#include "../kernel/panic.h"
#include "../kernel/pci.h"
#include "../kernel/kld_iommu.h"
#include "../kernel/kld_ioapic.h"
#include "../kernel/kld_supervisor.h"
#include "../kernel/kld_auto.h"
#include "../kernel/kld_display.h"
#include "../proc/smp.h"
#include "../proc/scheduler.h"
#include "../hal/hal.h"
#include "../fs/kvfs.h"
#include "../fs/persist.h"
#include "../fs/datafs.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../drivers/nvme.h"
#include "../drivers/ahci.h"
#include "../drivers/e1000.h"
#include "../drivers/usb.h"
#include "../drivers/disklog.h"
#include "../drivers/graphics.h"
#include "../drivers/cpu_detect.h"
#include "../system/warmswitch.h"
#include "../system/power.h"
#include "../system/user_mgmt.h"
#include "../ui/lockscreen.h"
#include "../ui/window_manager.h"
#include "../ui/kcast.h"
#include "../drivers/audio_server.h"
#include "../virt/vm_host.h"
#include "../virt/vmm.h"
#include "../system/kswap.h"
#include "panel.h"
#include "care.h"
#include "../system/screen_power.h"
#include "../virt/workguest.h"

extern "C" uint8_t kernel_data_start[], kernel_data_end[], kernel_boot_start[], kernel_boot_end[], kernel_boot_zero[];
extern "C" uint8_t kernel_text_start[], _start_efi64[];   // kernel_start and its like come with kimage.h
extern "C" const uint8_t _binary_keeper_bin_start[], _binary_keeper_bin_end[];
extern volatile uint32_t g_kbdiag_init[4];          // keyboard.cpp: did the ps/2 keyboard answer

namespace HotSwap {
namespace {
// in every kernel that can be taken: without it a kernel would not know that it is on trial and
// would write to the disk. the number changes when HotState does.
__attribute__((used)) const char g_stamp[] = "KURONO-HOTSWAP:1";

uint64_t g_phys = 0;                                // the block, 0 = there is none
bool     g_warm = false, g_back = false;
volatile bool g_trial = false, g_going = false, g_picture = false;
volatile bool g_handover = false;                   // the restart asked for is a swap's
bool g_story;                                       // last.txt says started, not finished
volatile uint32_t g_enter = 0, g_failing = 0;
volatile bool g_desktop = false;
volatile bool g_watch = false;                      // proved, but for a minute the old one is still at hand
char     g_break[24];
char     g_missing[160] = "it did not get as far as its own checks";
volatile uint64_t g_ticks[SMP_MAX_CPUS], g_tick_at[SMP_MAX_CPUS];
volatile uint32_t g_spin = 0, g_vmx_out = 0;
char g_want[256];                                   // what the going worker takes
uint32_t g_wait_ms = 5000;
bool     g_lowfull = false;

HotState* st() { return (HotState*)PMM::PhysToVirt(g_phys); }
inline uint64_t rdtsc() { uint32_t a, d; asm volatile("rdtsc" : "=a"(a), "=d"(d)); return ((uint64_t)d << 32) | a; }

// text
int  slen(const char* s) { int n = 0; while (s && s[n]) n++; return n; }
bool seq(const char* a, const char* b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
void scpy(char* d, const char* s, int max) { int i = 0; while (s && s[i] && i < max - 1) { d[i] = s[i]; i++; } d[i] = 0; }
void scat(char* d, const char* s, int max) { int n = slen(d); scpy(d + n, s, max - n); }
void snum(char* d, uint64_t v, int max) { char t[24]; int n = 0, k = 0; char r[24]; do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v); while (n) r[k++] = t[--n]; r[k] = 0; scat(d, r, max); }
void shex(char* d, uint64_t v, int max) { char r[19] = "0x"; int k = 2; bool on = false; for (int i = 60; i >= 0; i -= 4) { int x = (int)(v >> i) & 15; if (x || on || !i) { r[k++] = (char)(x < 10 ? '0' + x : 'a' + x - 10); on = true; } } r[k] = 0; scat(d, r, max); }
void say(const char* a, const char* b = nullptr, const char* c = nullptr) {
    SerialLogger::Log("[hot] "); SerialLogger::Log(a);
    if (b) SerialLogger::Log(b);
    if (c) SerialLogger::Log(c);
    SerialLogger::Log("\r\n");
}
bool word(const char* cl, const char* key, char* out, int max) {
    const int kl = slen(key);
    for (const char* p = cl; p && *p;) {
        while (*p == ' ') p++;
        int i = 0; while (i < kl && p[i] == key[i]) i++;
        if (i == kl) { int n = 0; while (p[i] && p[i] != ' ' && n < max - 1) out[n++] = p[i++]; out[n] = 0; return true; }
        while (*p && *p != ' ') p++;
    }
    return false;
}

// onto the keeper's own page table and out of this kernel. the table takes over the high half as
// it is now, so that the next instruction is still there. cpu 0 only: INIT there would reset the
// pc.
[[noreturn]] __attribute__((noinline, target("general-regs-only"))) void enter_keeper() {
    asm volatile("cli");
    uint64_t cr3, cr4;
    asm volatile("mov %%cr3,%0; mov %%cr4,%1" : "=r"(cr3), "=r"(cr4));
    const uint64_t* cur = (const uint64_t*)PMM::PhysToVirt(cr3 & 0x000FFFFFFFFFF000ull);
    uint64_t* k = (uint64_t*)PMM::PhysToVirt(g_phys + HOT_OFF_PML4);
    for (int i = 256; i < 512; i++) k[i] = cur[i];
    asm volatile(
        "mov %0,%%cr4\n"
        "mov %1,%%cr3\n"
        "mov %2,%%cr4\n"
        "jmp *%3\n"
        :: "r"(cr4 & ~0x80ull), "r"(g_phys + HOT_OFF_PML4), "r"(cr4 & ~0x20080ull), "r"(g_phys + HOT_OFF_CODE), "D"(g_phys) : "memory");
    __builtin_unreachable();
}
// from any cpu: cpu 0 has to do it, and an nmi reaches it whatever it does
__attribute__((target("general-regs-only"))) void leave() {
    asm volatile("cli");
    if (SMP::CpuIndex() == 0) enter_keeper();
    __atomic_store_n(&g_enter, 1u, __ATOMIC_SEQ_CST);
    SMP::SendNmi(0);
    const uint64_t t0 = rdtsc(), ms = st()->tsc_ms ? st()->tsc_ms : 3000000;
    while (rdtsc() - t0 < ms * 3000) asm volatile("pause");
    SerialLogger::Log("[hot] cpu 0 does not answer, the machine is reset\r\n");
}

// memory
bool range_free(uint64_t lo, uint64_t hi) {
    for (uint64_t p = lo; p < hi; p += 4096) if (PMM::IsFrameUsed(p)) return false;
    return true;
}
// a run of frames of our own choice: clear of every address a kernel image, a program at a fixed
// address or the crash record wants
uint64_t grab(uint64_t bytes, uint64_t from, uint64_t to) {
    if (to > PMM::GetPhysTop()) to = PMM::GetPhysTop();
    const uint64_t step = bytes < 0x200000 ? 0x10000 : 0x200000;        // a small piece fits between two others
    for (uint64_t at = (from + step - 1) & ~(step - 1); at + bytes <= to; at += step) {
        if (at < 0x40400000ull && at + bytes > 0x3FA00000ull) continue;       // fixed user stack (pmm.cpp)
        if (!range_free(at, at + bytes)) continue;
        uint64_t p = at;
        for (; p < at + bytes; p += 4096) if (!PMM::AllocFrameAt(p)) break;
        if (p == at + bytes) return at;
        PMM::FreeContiguous(at, (p - at) >> 12);
    }
    return 0;
}
constexpr uint64_t LOWEST = 0x1C200000ull;          // above the window for programs and the crash record
uint64_t grab_big(uint64_t bytes) {
    uint64_t a = grab(bytes, 0x100000000ull, ~0ull);
    return a ? a : grab(bytes, LOWEST, 0x100000000ull);
}
void drop(HotImage& m) {
    if (m.room && !g_warm) PMM::FreeContiguous(m.room, m.room_len >> 12);
}

// the block and the keeper in it
bool make_block(char* why, int max) {
    if (g_phys) return true;
    const uint64_t n = (uint64_t)(_binary_keeper_bin_end - _binary_keeper_bin_start);
    if (n > HOT_CODE_BYTES) { scpy(why, "the keeper is too large", max); return false; }
    uint64_t at = grab(HOT_BYTES, LOWEST, 0x100000000ull);
    if (!at) { scpy(why, "no free memory below 4 GB in one piece", max); return false; }
    uint8_t* b = (uint8_t*)PMM::PhysToVirt(at);
    __builtin_memset(b, 0, HOT_BYTES);
    uint64_t *l4 = (uint64_t*)(b + HOT_OFF_PML4), *l3 = (uint64_t*)(b + HOT_OFF_PDPT);
    for (uint64_t i = 0; i < 512; i++) l3[i] = (i << 30) | 0x83;
    l4[0] = (at + HOT_OFF_PDPT) | 3;
    HotState* s = (HotState*)b;
    s->magic = HOT_MAGIC; s->version = HOT_VERSION; s->bytes = HOT_BYTES; s->phys = at; s->alarm = -1;
    g_phys = at;
    return true;
}
void put_keeper() {
    uint8_t* b = (uint8_t*)PMM::PhysToVirt(g_phys + HOT_OFF_CODE);
    const uint64_t n = (uint64_t)(_binary_keeper_bin_end - _binary_keeper_bin_start);
    for (uint64_t i = 0; i < HOT_CODE_BYTES; i++) b[i] = i < n ? _binary_keeper_bin_start[i] : 0;
}
bool room_for(HotImage& m, uint64_t bytes, char* why, int max) {
    if (m.room && m.room_len >= bytes) return true;
    // after a swap the old places belong to the memory map's holes, not to us
    drop(m);
    uint64_t want = (bytes + (6ull << 20) + 0x1FFFFF) & ~0x1FFFFFull;        // the next one may be a little larger
    m.room = grab_big(want); m.room_len = m.room ? want : 0; m.valid = 0;
    if (!m.room) { scpy(why, "not enough free memory in one piece for a second kernel (", max); snum(why, want >> 20, max); scat(why, " MB)", max); }
    return m.room != 0;
}

uint64_t sum_of(const HotImage& m) {
    uint64_t h = 0xCBF29CE484222325ull;
    for (uint32_t i = 0; i < m.nseg; i++) h = hot_sum((const uint64_t*)PMM::PhysToVirt(m.seg[i].src), m.seg[i].filesz, h);
    return h;
}

// the kernel that runs now, as it was when it started: code and constants never change, and .data
// was set aside before the first line that could (Hyper::Early)
bool keep_running(HotImage& m, char* why, int max) {
    const uint64_t build = KPanicLog::BuildId();
    if (m.valid && m.build == build && sum_of(m) == m.sum) return true;
    const uint8_t* clean; uint32_t clean_len;
    if (!Hyper::CleanData(&clean, &clean_len)) { scpy(why, "there is no clean copy of the running kernel", max); return false; }
    const uint64_t boot = (uint64_t)(kernel_boot_zero - kernel_boot_start), fixed = (uint64_t)(kernel_data_start - &kernel_start);
    const uint64_t need = ((boot + 4095) & ~4095ull) + fixed + clean_len;
    if (!room_for(m, need, why, max)) return false;
    m.valid = 0; m.nseg = 3;
    uint64_t at = m.room;
    m.seg[0] = { (uint64_t)kernel_boot_start, at, boot, (uint64_t)(kernel_boot_end - kernel_boot_start) };
    __builtin_memcpy(PMM::PhysToVirt(at), PMM::PhysToVirt((uint64_t)kernel_boot_start), boot);
    at += (boot + 4095) & ~4095ull;
    m.seg[1] = { (uint64_t)&kernel_phys_start, at, fixed, fixed };
    __builtin_memcpy(PMM::PhysToVirt(at), &kernel_start, fixed);
    at += fixed;
    m.seg[2] = { (uint64_t)&kernel_phys_start + fixed, at, clean_len, (uint64_t)(&kernel_end - kernel_data_start) };
    __builtin_memcpy(PMM::PhysToVirt(at), clean, clean_len);
    m.entry = (uint64_t)_start_efi64;
    m.build = build;
    scpy(m.name, "the kernel that ran before", sizeof(m.name));
    m.sum = sum_of(m);
    m.valid = 1;
    return true;
}

uint64_t rd64(const uint8_t* p) { return *(const uint64_t*)p; }
uint32_t rd32(const uint8_t* p) { return *(const uint32_t*)p; }
uint16_t rd16(const uint8_t* p) { return *(const uint16_t*)p; }

// a kernel from a file: checked before anything is closed
bool load_file(HotImage& m, const char* path, char* why, int max) {
    const int size = KVFS::GetFileSize(path);
    if (size <= 0) { scpy(why, "cannot read ", max); scat(why, path, max); return false; }
    if (size < (1 << 20) || size > (200 << 20)) { scpy(why, "the file has the wrong size for a kernel", max); return false; }
    uint8_t h[1024];
    if (KVFS::ReadFileAt(path, 0, h, sizeof(h)) != (int)sizeof(h)) { scpy(why, "the file cannot be read", max); return false; }
    if (h[0] != 0x7f || h[1] != 'E' || h[2] != 'L' || h[3] != 'F' || h[4] != 2 || h[5] != 1 || rd16(h + 18) != 62 || rd16(h + 16) != 2) { scpy(why, "the file is not a kernel (no x86_64 ELF program)", max); return false; }
    const uint64_t ph = rd64(h + 32), sh = rd64(h + 40);
    const uint32_t phn = rd16(h + 56), shn = rd16(h + 60);
    if (rd16(h + 54) != 56 || !phn || phn > 8 || ph + phn * 56ull > sizeof(h)) { scpy(why, "the file is not a Kurono kernel (program headers)", max); return false; }
    if (rd16(h + 58) != 64 || !shn || sh + shn * 64ull > (uint64_t)size) { scpy(why, "the file is cut off", max); return false; }
    HotSeg seg[6]; uint32_t n = 0;
    uint64_t top = 0;
    for (uint32_t i = 0; i < phn; i++) {
        const uint8_t* p = h + ph + i * 56;
        if (rd32(p) != 1) continue;
        const uint64_t off = rd64(p + 8), pa = rd64(p + 24), fs = rd64(p + 32), ms = rd64(p + 40);
        if (off > (uint64_t)size || fs > (uint64_t)size - off) { scpy(why, "the file is cut off", max); return false; }
        if (n >= 6 || ms < fs || pa < 0x100000 || pa + ms > LOWEST || pa + ms < pa) { scpy(why, "the file is not a Kurono kernel (load addresses)", max); return false; }
        seg[n++] = { pa, off, fs, ms };
        if (pa + ms > top) top = pa + ms;
    }
    if (n < 2 || seg[0].dst != 0x100000 || seg[1].dst != (uint64_t)&kernel_phys_start) { scpy(why, "the file is not a Kurono kernel (load addresses)", max); return false; }
    // only what is loaded is kept: half of the file is for the debugger
    uint64_t need = 0, from[6];
    for (uint32_t i = 0; i < n; i++) { from[i] = need; need += (seg[i].filesz + 4095) & ~4095ull; }
    if (!room_for(m, need, why, max)) return false;
    m.valid = 0;
    uint8_t* d = (uint8_t*)PMM::PhysToVirt(m.room);
    for (uint32_t i = 0; i < n; i++) for (uint64_t at = 0; at < seg[i].filesz;) {
        const uint64_t left = seg[i].filesz - at;
        const int got = KVFS::ReadFileAt(path, (uint32_t)(seg[i].src + at), d + from[i] + at, left > (1u << 20) ? 1u << 20 : (uint32_t)left);
        if (got <= 0) { scpy(why, "the file cannot be read to its end", max); return false; }
        at += (uint64_t)got;
    }
    // the way in, as the efi loader finds it: tag 9 of the multiboot2 header
    uint64_t entry = 0;
    for (uint32_t i = 0; i + 16 < 0x8000 && !entry; i += 8) {
        const uint8_t* q = d + from[0] + i;
        if (rd32(q) != 0xE85250D6u) continue;
        const uint32_t len = rd32(q + 8);
        for (uint32_t t = 16; t + 8 <= len && t < 512;) {
            const uint32_t ty = rd16(q + t), sz = rd32(q + t + 4);
            if (!ty || sz < 8) break;
            if (ty == 9) entry = rd32(q + t + 8);
            t += (sz + 7) & ~7u;
        }
        break;
    }
    if (entry < seg[0].dst || entry >= seg[0].dst + seg[0].filesz) { scpy(why, "the file is not a Kurono kernel (no way in)", max); return false; }
    // the stamp, and the build number that crash records use too
    const int sl = slen(g_stamp);
    bool stamp = false;
    for (uint32_t s = 0; s < n && !stamp; s++) for (uint64_t i = 0; i + (uint64_t)sl < seg[s].filesz; i++) {
        const uint8_t* q = d + from[s] + i;
        if (*q != (uint8_t)g_stamp[0] || rd64(q) != rd64((const uint8_t*)g_stamp)) continue;
        int k = 8; while (k <= sl && q[k] == (uint8_t)g_stamp[k]) k++;
        if (k > sl) { stamp = true; break; }
    }
    if (!stamp) { scpy(why, "that kernel cannot be swapped in: it is too old (or too new) to know the trial. Install it instead: kos kernel install", max); return false; }
    // a kernel without the driver table would leave the touchpad and wi-fi gone after a swap,
    // so it is refused.
    if (KldAuto::ImageLacksTable(d, from[n - 1] + seg[n - 1].filesz)) { scpy(why, "that kernel has no driver table: Wi-Fi, touchpad and graphics drivers would not start. Build it again, kwork build takes the table of this system", max); return false; }
    m.build = 0;
    for (uint32_t i = 0; i < shn; i++) {
        uint8_t q[64];
        if (KVFS::ReadFileAt(path, (uint32_t)(sh + i * 64), q, 64) != 64) { scpy(why, "the file cannot be read to its end", max); return false; }
        if (rd32(q + 4) != 1 || rd64(q + 16) != (uint64_t)kernel_text_start) continue;   // the first code of the high half
        const uint64_t off = rd64(q + 24), len = rd64(q + 32);
        for (uint32_t k = 0; k < n; k++)
            if (off >= seg[k].src && off + len <= seg[k].src + seg[k].filesz) m.build = KPanicLog::Hash(d + from[k] + (off - seg[k].src), len, KPanicLog::OFFSET);
    }
    m.nseg = n;
    for (uint32_t i = 0; i < n; i++) { m.seg[i] = seg[i]; m.seg[i].src = m.room + from[i]; }
    m.entry = entry;
    int cut = 0;
    for (int i = 0; path[i]; i++) if (path[i] == '/') cut = i + 1;
    scpy(m.name, path + cut, sizeof(m.name));
    m.sum = sum_of(m);
    m.valid = 1;
    return true;
}

bool start_info(uint32_t i, const char* extra, char* why, int max) {
    HotState* s = st();
    const uint8_t* src; uint32_t len;
    if (!Hyper::StartInfo(&src, &len)) { scpy(why, "the start information of this kernel is not there", max); return false; }
    HotHole hole[3] = { { g_phys, HOT_BYTES }, { s->img[0].room, s->img[0].room_len }, { s->img[1].room, s->img[1].room_len } };
    HotScreen scr = { s->fb, s->fb_w, s->fb_h, s->fb_pitch, s->fb_bpp };
    char words[96];
    scpy(words, "kurono.hot=", sizeof(words)); shex(words, g_phys, sizeof(words));
    if (extra && *extra) { scat(words, " ", sizeof(words)); scat(words, extra, sizeof(words)); }
    uint8_t* d = (uint8_t*)PMM::PhysToVirt(g_phys + HOT_OFF_MBI + i * HOT_MBI_BYTES);
    if (!hot_build_mbi(src, len, hole, 3, &scr, words, d, HOT_MBI_BYTES)) { scpy(why, "the start information does not fit", max); return false; }
    s->img[i].mbi = g_phys + HOT_OFF_MBI + i * HOT_MBI_BYTES;
    return true;
}

// the timer whose message is an nmi (freezerec.cpp uses another one the same way)
void find_alarm(HotState* s) {
    s->alarm = -1; s->hpet = 0;
    const uint64_t base = 0xFED00000ull;
    volatile uint64_t* h = (volatile uint64_t*)base;
    const uint64_t cap = h[0], fs = cap >> 32;
    if (!cap || cap == ~0ull || !(cap & 0xFF) || fs < 1000 || fs > 100000000) return;
    s->hpet = base;
    PerCpu* p = SMP::ByIndex(0);
    s->bsp_apic = p ? p->apic_id : 0;
    if (s->bsp_apic > 254) return;
    for (int i = (int)((cap >> 8) & 31); i >= 0; i--) {
        const uint64_t t = h[(0x100 + 0x20 * i) / 8];
        if (!(t & (1ull << 15))) continue;
        s->alarm = i;
        s->alarm64 = (t & (1ull << 5)) && (cap & (1ull << 13));
        if (!s->alarm64 && (uint64_t)s->trial_ms * 1000000000000ull / fs > 0x7FFFFFFFull) s->alarm = -1;
        return;
    }
}
// looking at 256 buses costs a machine under a hypervisor half a second each time, and about ten drivers do
uint32_t last_bus() {
    uint32_t last = 0;
    for (uint32_t bus = 0; bus < 256; bus++) for (uint32_t dev = 0; dev < 32; dev++) for (uint32_t fn = 0; fn < 8; fn++) {
        const uint32_t a = (1u << 31) | (bus << 16) | (dev << 11) | (fn << 8);
        if ((PCI::Read32Raw(a) & 0xFFFF) == 0xFFFF) { if (!fn) break; continue; }
        if (bus > last) last = bus;
        const uint32_t head = (PCI::Read32Raw(a | 0x0C) >> 16) & 0xFF;
        if ((head & 0x7F) == 1) { const uint32_t sub = (PCI::Read32Raw(a | 0x18) >> 16) & 0xFF; if (sub > last) last = sub; }
        if (!fn && !(head & 0x80)) break;
    }
    return last;
}
void count_input(uint32_t* kb, uint32_t* pt, uint32_t* ps2) {
    *kb = *pt = *ps2 = 0;
    if (HotSwap::Break("nokbd")) return;
    *ps2 = g_kbdiag_init[2] && g_kbdiag_init[3] == 0xFA;
    if (!USB::IsHIDInputEnabled()) return;
    for (int g = 0; g < USB::ControllerCount() * USB_MAX_DEVICES; g++) {
        if (!USB::GidValid(g)) continue;
        const USBDeviceRuntime* r = USB::GidRuntime(g);
        if (!r || !r->in_use) continue;
        for (int i = 0; i < USB_MAX_INTR_EPS; i++) {
            if (!r->intr[i].used) continue;
            if (r->intr[i].role == USB_HID_KEYBOARD) ++*kb;
            if (r->intr[i].role == USB_HID_MOUSE) ++*pt;
        }
    }
}
// what the disk looks like now that nobody writes to it any more
bool note_disk(HotState* s) {
    s->nblock = 0; s->lbasz = NVMe::GetLBASize();
    uint64_t lo, end;
    if (!NVMe::IsDetected() || !s->lbasz || !DiskLog::PartitionRange(&lo, &end) || end <= lo) return false;
    const uint32_t per = HOT_BLOCK_BYTES / s->lbasz;
    uint8_t* b = (uint8_t*)PMM::AllocBytes(HOT_BLOCK_BYTES);
    if (!b) return false;
    for (uint32_t i = 0; i < HOT_BLOCKS; i++) {
        // the partition table, the first blocks of the partition, then spread over all of it
        uint64_t lba = i == 0 ? 0 : i < 16 ? lo + (uint64_t)(i - 1) * per : lo + (end - lo - per) / HOT_BLOCKS * i / per * per;
        if (!NVMe::Read(lba, per, b)) continue;
        s->block[s->nblock].lba = lba;
        s->block[s->nblock++].hash = hot_sum((const uint64_t*)b, HOT_BLOCK_BYTES);
    }
    PMM::FreeBytes(b, HOT_BLOCK_BYTES);
    return s->nblock >= HOT_BLOCKS / 2;
}
const char SCRATCH83[] = "HOTSWAP TST";

uint32_t g_trial_ms = 20000;
bool g_test = false;                                // kurono.hot.test=1: kernels may be broken on purpose
char g_extra[64];

bool screen_now(char* why, int max) {
    uint64_t fb; uint32_t pitch, w, h; uint8_t bpp;
    if (!KernelPanic::GetFramebuffer(&fb, &pitch, &w, &h, &bpp) || bpp != 32) { scpy(why, "the screen is not a plain framebuffer", max); return false; }
    HotState* s = st();
    s->fb = PMM::VirtToPhys(fb); s->fb_w = w; s->fb_h = h; s->fb_pitch = pitch; s->fb_bpp = bpp;
    return true;
}
// everything that can be refused is refused here, with nothing closed yet
bool prepare(const char* file, char* why, int max) {
    if (Hyper::Active()) { scpy(why, "Kurono runs under its hypervisor (kurono.hyper=1), which does not know two kernels yet", max); return false; }
    if (OnTrial()) { scpy(why, "this kernel is on trial itself", max); return false; }
    uint32_t a, b, c, d;
    asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000001u), "c"(0));
    if (!((d >> 26) & 1)) { scpy(why, "this processor has no 1 GB pages", max); return false; }
    if (!KldIommu::CanSleep()) { scpy(why, "the AMD protection for drivers cannot be handed over yet", max); return false; }
    if (KldDisplay::Ready()) { scpy(why, "a graphics driver container draws the screen, and the next kernel could not go on with that picture yet", max); return false; }
    if (!NVMe::IsDetected() || !DiskLog::Ready()) { scpy(why, "Kurono's own partition on an NVMe disk is needed for the proof", max); return false; }
    uint64_t held = 0;                                   // a test: nothing is left in one piece below 4 gb
    if (g_lowfull) for (uint64_t at = LOWEST; at < 0x100000000ull; at += 0x10000) if (PMM::AllocFrameAt(at)) { *(uint64_t*)PMM::PhysToVirt(at) = held; held = at; }
    const bool have = make_block(why, max);
    while (held) { const uint64_t next = *(uint64_t*)PMM::PhysToVirt(held); PMM::FreeFrame(held); held = next; }
    if (!have) return false;
    if (!screen_now(why, max)) return false;
    HotState* s = st();
    const uint32_t me = s->running & 1, other = me ^ 1;
    if (!keep_running(s->img[me], why, max)) return false;
    if (seq(file, "back")) {
        if (!s->img[other].valid || sum_of(s->img[other]) != s->img[other].sum) { scpy(why, "there is no kernel to go back to", max); return false; }
    } else if (seq(file, "self")) {
        // the same kernel once more, for tests
        HotImage& m = s->img[other];
        uint64_t len_now = 0;
        for (uint32_t i = 0; i < s->img[me].nseg; i++) { const uint64_t e = s->img[me].seg[i].src + s->img[me].seg[i].filesz - s->img[me].room; if (e > len_now) len_now = e; }
        if (!room_for(m, len_now, why, max)) return false;
        const uint64_t room = m.room, len = m.room_len;
        m = s->img[me]; m.room = room; m.room_len = len;
        __builtin_memcpy(PMM::PhysToVirt(room), PMM::PhysToVirt(s->img[me].room), len_now);
        for (uint32_t i = 0; i < m.nseg; i++) m.seg[i].src = m.seg[i].src - s->img[me].room + room;
        scpy(m.name, "the same kernel", sizeof(m.name));
    } else if (!load_file(s->img[other], file, why, max)) return false;
    if (seq(g_extra, "kurono.hot.break=image")) ((uint8_t*)PMM::PhysToVirt(s->img[other].seg[1].src))[4096] ^= 1;   // a test
    put_keeper();
    if (!start_info(me, "", why, max) || !start_info(other, g_extra, why, max)) return false;
    s->next = other;
    s->last_bus = last_bus();
    s->trial_ms = g_trial_ms;
    // 4 KB of the partition that belong to nobody else, for the write test
    uint64_t lba = 0, span = 0; uint32_t sz = 0;
    if (DiskLog::RootFileExtent(SCRATCH83, &lba, &span, &sz) != 0) {
        uint8_t* z = (uint8_t*)PMM::AllocBytes(HOT_BLOCK_BYTES);
        if (z) { __builtin_memset(z, 0, HOT_BLOCK_BYTES); DiskLog::WriteRootFile(SCRATCH83, z, HOT_BLOCK_BYTES); PMM::FreeBytes(z, HOT_BLOCK_BYTES); }
        if (DiskLog::RootFileExtent(SCRATCH83, &lba, &span, &sz) != 0) lba = 0;
    }
    s->scratch = span >= HOT_BLOCK_BYTES ? lba : 0;
    if (!s->scratch) { scpy(why, "no room on the KURONO partition for the write test", max); return false; }
    return true;
}

// proofs
bool see_disk(const char** why) {
    HotState* s = st();
    const uint32_t per = s->lbasz ? HOT_BLOCK_BYTES / s->lbasz : 0;
    if (!NVMe::IsDetected() || !per || NVMe::GetLBASize() != s->lbasz) { *why = "the disk was not found"; return false; }
    static uint8_t* b = nullptr;
    if (!b) b = (uint8_t*)PMM::AllocBytes(HOT_BLOCK_BYTES * 2);
    if (!b) { *why = "no memory for the disk check"; return false; }
    for (uint32_t i = 0; i < s->nblock; i++) {
        if (!NVMe::ReadRaw(s->block[i].lba, per, b)) { *why = "the disk cannot be read"; return false; }
        if (hot_sum((const uint64_t*)b, HOT_BLOCK_BYTES) != s->block[i].hash) { *why = "the disk gives wrong data"; return false; }
    }
    const uint64_t seed = rdtsc();
    for (uint32_t i = 0; i < HOT_BLOCK_BYTES / 8; i++) ((uint64_t*)b)[i] = seed * (i + 1);
    uint8_t* r = b + HOT_BLOCK_BYTES;
    if (!NVMe::WriteHeld(s->scratch, per, b) || !NVMe::FlushHeld()) { *why = "the disk does not take a write"; return false; }
    if (!NVMe::ReadRaw(s->scratch, per, r) || __builtin_memcmp(b, r, HOT_BLOCK_BYTES)) { *why = "what was written to the disk does not come back"; return false; }
    return true;
}
bool see_input(const char** why) {
    HotState* s = st();
    uint32_t kb, pt, ps2;
    count_input(&kb, &pt, &ps2);
    if (kb < s->keyboards || (s->ps2 && !ps2)) { *why = "no keyboard"; return false; }
    if (pt < s->pointers) { *why = "no mouse or touchpad"; return false; }
    return true;
}
// what the screen shows is what was drawn, it is not one colour, and it goes on
bool see_screen(const char** why) {
    static uint32_t s_first = 0;
    if (!g_desktop) { *why = "no desktop"; return false; }
    Graphics::PresentStats ps = {};
    Graphics::GetPresentStats(&ps);
    const uint32_t f = (uint32_t)ps.frames;
    if (!s_first) s_first = f ? f : 1;
    Graphics::MarkUIDirty();
    if (f - s_first < 5) { *why = "the desktop draws nothing"; return false; }
    HotState* s = st();
    uint64_t fb; uint32_t pitch, w, h; uint8_t bpp;
    if (!KernelPanic::GetFramebuffer(&fb, &pitch, &w, &h, &bpp) || bpp != 32) { *why = "no screen"; return false; }
    if (PMM::VirtToPhys(fb) != s->fb) return true;     // another display driver took over since: its own checks count
    const uint8_t* back = Graphics::GetBackBuffer();
    const bool cmp = back && Graphics::GetUIScale() == 100 && !Graphics::MultiActive() && (uint32_t)Graphics::GetWidth() == w && (uint32_t)Graphics::GetHeight() == h;
    uint32_t same = 0, n = 0, colours = 0, seen[16];
    for (uint32_t y = h / 48; y < h; y += h / 24) for (uint32_t x = w / 64; x < w; x += w / 32) {
        const uint32_t v = *(volatile const uint32_t*)(fb + (uint64_t)y * pitch + x * 4ull) & 0xFFFFFF;
        n++;
        if (cmp && (*(const uint32_t*)(back + (uint64_t)y * Graphics::GetPitch() + x * 4ull) & 0xFFFFFF) == v) same++;
        bool old = false;
        for (uint32_t i = 0; i < colours; i++) old |= seen[i] == v;
        if (!old && colours < 16) seen[colours++] = v;
    }
    if (colours < 4) { *why = "the screen is empty"; return false; }
    if (cmp && same * 10 < n * 8) { *why = "the screen does not show what was drawn"; return false; }
    return true;
}
bool see_cpus(const char** why) {
    HotState* s = st();
    if (SMP::OnlineCount() < s->cpus) { *why = "not every processor came back"; return false; }
    static uint64_t was[SMP_MAX_CPUS]; static uint64_t at = 0;
    const uint64_t now = Timer::GetRealMs64();
    if (!at) { for (uint32_t i = 0; i < SMP_MAX_CPUS; i++) was[i] = g_ticks[i]; at = now; return false; }     // looked at for a second first
    if (now - at < 1000) return false;
    bool all = true;
    for (uint32_t i = 0; i < SMP::CpuCount() && i < SMP_MAX_CPUS; i++) {
        PerCpu* p = SMP::ByIndex(i);
        if (p && p->online && g_ticks[i] == was[i]) all = false;
        was[i] = g_ticks[i];
    }
    at = now;
    if (!all) *why = "a processor stands still";
    return all;
}

const char* cause_name(uint32_t c) {
    switch (c) {
        case HOT_C_PANIC: return "crash";
        case HOT_C_DEADLINE: return "not proved in time";
        case HOT_C_ALARM: return "hang with interrupts off";
        case HOT_C_EARLY_FAULT: return "crash during the first steps";
        case HOT_C_ASKED: return "stopped by the owner";
        case HOT_C_IMAGE: return "damaged in memory";
        case HOT_C_RESTART: return "wanted a restart";
        default: return "unknown";
    }
}
uint32_t ms_between(uint64_t a, uint64_t b) { const uint64_t m = st()->tsc_ms; return a && b > a && m ? (uint32_t)((b - a) / m) : 0; }

const char* const DIR = "/home/user/.kurono/hotswap";
// what happened, for claude and everybody else who can read a file
void write_story(const char* result) {
    HotState* s = st();
    KVFS::Mkdirs(DIR);
    static char o[4096 + HOT_LOG_BYTES];
    o[0] = 0;
    const int mx = (int)sizeof(o);
    auto line = [&](const char* k, const char* v) { scat(o, k, mx); scat(o, "=", mx); scat(o, v, mx); scat(o, "\n", mx); };
    auto num = [&](const char* k, uint64_t v) { scat(o, k, mx); scat(o, "=", mx); snum(o, v, mx); scat(o, "\n", mx); };
    auto hex = [&](const char* k, uint64_t v) { scat(o, k, mx); scat(o, "=", mx); shex(o, v, mx); scat(o, "\n", mx); };
    const uint32_t now = s->running & 1, was = now ^ 1;
    line("result", result);
    if (s->what[0]) line("what", s->what);
    line("running", s->img[now].name); hex("running_build", s->img[now].build);
    line("other", s->img[was].name); hex("other_build", s->img[was].build);
    if (s->phase == HOT_BACK) {
        line("cause", cause_name(s->cause)); line("reason", s->reason);
        if (s->cause == HOT_C_EARLY_FAULT) { num("fault", s->fault[0]); hex("fault_at", s->fault[2]); hex("fault_address", s->fault[5]); }
        num("ran_ms", ms_between(s->t_kernel, s->t_back));
        line("disk", s->t_kept ? "it had proved itself before, what it wrote until then is on the disk" : "untouched by the new kernel");
    }
    if (s->phase == HOT_KEPT) {
        num("to_desktop_ms", ms_between(s->t_asked, s->t_desktop));
        num("picture_stood_still_ms", ms_between(s->t_go, s->t_desktop));
    } else num("back_after_ms", ms_between(s->t_asked, s->t_desktop));
    if (s->phase == HOT_KEPT) { num("to_proof_ms", ms_between(s->t_asked, s->t_kept)); num("held_kb", HotHold::Bytes() >> 10); num("held_writes", HotHold::Writes()); }
    num("swaps", s->swaps); num("backs", s->backs);
    num("used_mb", PMM::GetUsedFrames() >> 8); num("free_mb", PMM::GetFreeFrames() >> 8);
    num("kept_for_swaps_mb", (s->img[0].room_len + s->img[1].room_len) >> 20);
    if (s->phase == HOT_BACK && s->log_len) {
        scat(o, "the last lines of the new kernel:\n", mx);
        const char* l = (const char*)PMM::PhysToVirt(g_phys + HOT_OFF_LOG);
        int n = slen(o);
        for (uint32_t i = 0; i < s->log_len && i < HOT_LOG_BYTES && n < mx - 1; i++) if (l[i]) o[n++] = l[i];
        o[n] = 0;
    }
    char path[96];
    scpy(path, DIR, sizeof(path)); scat(path, "/last.txt", sizeof(path));
    KVFS::WriteFile(path, o, (uint32_t)slen(o));
    KVFS::Chown(DIR, 1000, 1000); KVFS::Chown(path, 1000, 1000);
}

constexpr uint32_t WATCH_MS = 10000, WATCH_FOR_MS = 60000;
// the time by which the next sign of life has to come: for the timer tick and for the board's timer
void push(HotState* s, uint32_t ms) {
    s->deadline = rdtsc() + s->tsc_ms * ms;
    if (!s->hpet || s->alarm < 0) return;
    volatile uint64_t* h = (volatile uint64_t*)s->hpet;
    const uint64_t at = h[0xF0 / 8] + (uint64_t)(ms + 300) * 1000000000000ull / (h[0] >> 32);
    h[(0x108 + 0x20 * s->alarm) / 8] = s->alarm64 ? at : (at & 0xFFFFFFFFull);
}
void stop_watch() {
    HotState* s = st();
    __atomic_store_n(&g_watch, false, __ATOMIC_SEQ_CST);
    s->deadline = 0;
    if (s->hpet && s->alarm >= 0) {
        volatile uint64_t* t = (volatile uint64_t*)(s->hpet + 0x100 + 0x20 * (uint32_t)s->alarm);
        t[0] = t[0] & ~4ull;
    }
    if (s->tco) { WarmSwitch::WdtArm(60); WarmSwitch::WdtDisarm(); s->tco = 0; }
}
// written before the jump. it is still there after a cold start when the machine had to be reset, or lost
// its power, in the middle
const char STARTED[] = "result=started, not finished\n";
// the swap was called off after it said the restart was starting: last.txt must not read as a
// swap the PC died in the middle of.
void story_off(const char* why) {
    if (!g_story) return;
    g_story = false;
    HotState* s = st();
    static char o[600];
    scpy(o, "result=not started, called off\nreason=", sizeof(o));
    for (int i = 0; why && why[i] && i < 200; i++) { char c = why[i]; if (c < ' ') c = ' '; char t[2] = { c, 0 }; scat(o, t, sizeof(o)); }
    scat(o, "\n", sizeof(o));
    if (s) {
        scat(o, "new=", sizeof(o)); scat(o, s->img[s->next & 1].name, sizeof(o));
        scat(o, "\nnew_build=", sizeof(o)); shex(o, s->img[s->next & 1].build, sizeof(o));
        scat(o, "\nold_build=", sizeof(o)); shex(o, s->img[s->running & 1].build, sizeof(o));
        scat(o, "\nwhat=", sizeof(o)); scat(o, s->what, sizeof(o)); scat(o, "\n", sizeof(o));
    }
    char path[96];
    scpy(path, DIR, sizeof(path)); KVFS::Mkdirs(DIR); scat(path, "/last.txt", sizeof(path));
    KVFS::WriteFile(path, o, (uint32_t)slen(o));
    KVFS::Chown(path, 1000, 1000);
}
void story_started() {
    g_story = true;
    HotState* s = st();
    static char o[400];
    scpy(o, STARTED, sizeof(o));
    scat(o, "new=", sizeof(o)); scat(o, s->img[s->next & 1].name, sizeof(o)); scat(o, "\nnew_build=", sizeof(o)); shex(o, s->img[s->next & 1].build, sizeof(o));
    scat(o, "\nold_build=", sizeof(o)); shex(o, s->img[s->running & 1].build, sizeof(o)); scat(o, "\nwhat=", sizeof(o)); scat(o, s->what, sizeof(o)); scat(o, "\n", sizeof(o));
    char path[96];
    scpy(path, DIR, sizeof(path)); KVFS::Mkdirs(DIR); scat(path, "/last.txt", sizeof(path));
    KVFS::WriteFile(path, o, (uint32_t)slen(o));
    KVFS::Chown(path, 1000, 1000);
}
bool line_of(const char* t, const char* key, char* out, int max) {
    const int k = slen(key);
    for (const char* p = t; *p;) {
        int i = 0; while (i < k && p[i] == key[i]) i++;
        if (i == k) { int n = 0; while (p[i] && p[i] != '\n' && n < max - 1) out[n++] = p[i++]; out[n] = 0; return true; }
        while (*p && *p != '\n') p++;
        if (*p) p++;
    }
    return false;
}
bool story_unfinished() {
    char path[96], o[64];
    scpy(path, DIR, sizeof(path)); scat(path, "/last.txt", sizeof(path));
    const int n = KVFS::ReadFile(path, o, sizeof(o) - 1);
    if (n < (int)sizeof(STARTED) - 1) return false;
    o[sizeof(STARTED) - 1] = 0;
    return seq(o, STARTED);
}
void after_reset() {
    char path[96]; static char o[900];
    scpy(path, DIR, sizeof(path)); scat(path, "/last.txt", sizeof(path));
    const int n = KVFS::ReadFile(path, o, 400);
    o[n > 0 ? n : 0] = 0;
    static char t[1300];
    scpy(t, "result=the old kernel is back, after a restart of the whole PC\ncause=the machine was reset or lost its power\n"
            "reason=the new kernel neither proved itself nor left a word: a triple fault, a hang that only the watchdog of the board ended, or a power cut\n"
            "disk=the start files were not touched by the swap, so the PC started the installed kernel\n", sizeof(t));
    const char* rest = o; while (*rest && *rest != '\n') rest++;
    if (*rest) scat(t, rest + 1, sizeof(t));
    KVFS::WriteFile(path, t, (uint32_t)slen(t));
    KVFS::Chown(path, 1000, 1000);
    say("BACK after a restart of the PC: the swap before it was not finished");
    {   // the build number and the words were written down before the jump
        char v[130]; uint64_t b = 0;
        if (line_of(o, "new_build=", v, sizeof(v))) for (int i = 2; v[i]; i++) b = b << 4 | (uint64_t)(v[i] <= '9' ? v[i] - '0' : v[i] - 'a' + 10);
        if (!line_of(o, "what=", v, sizeof(v))) v[0] = 0;
        HotCare::Write("back", b, 0, v[0] ? v : "a new kernel", "the PC was reset or lost its power in the middle");
    }
    while (!g_desktop) Scheduler::SleepMs(50);
    HotPanel::Show(HotPanel::BAD, "The old kernel is back", "The PC restarted in the middle of the kernel swap. Your files are as they were.", "OK", 20, 0);
    KSwap::SessionRestore();
    KSwap::SessionForget();
}
// one line for the list that is read later.
void note_line(bool ok) {
    HotState* s = st();
    const uint32_t bad = ok ? s->running & 1 : (s->running & 1) ^ 1;
    HotCare::Write(ok ? "in" : "back", s->img[bad].build, ok ? ms_between(s->t_asked, s->t_desktop) : 0, s->what[0] ? s->what : s->img[bad].name, ok ? "" : s->reason);
}
void kept() {
    HotState* s = st();
    const uint64_t kb = HotHold::Bytes() >> 10;
    say("proved, the disk gets what had to wait");
    if (!HotHold::Commit()) Fail(HOT_C_DEADLINE, "the disk refused the writes that had waited for the proof");
    // the disk is its own now. a crash or a hang in the next minute still ends in the old kernel,
    // which then finds a disk as after a power cut
    push(s, WATCH_MS);
    s->phase = HOT_KEPT;
    __atomic_store_n(&g_watch, true, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_trial, false, __ATOMIC_SEQ_CST);
    s->t_kept = rdtsc();
    s->swaps++;
    char m[160]; m[0] = 0;
    snum(m, ms_between(s->t_asked, s->t_desktop), sizeof(m)); scat(m, " ms to the desktop, proved after ", sizeof(m));
    snum(m, ms_between(s->t_asked, s->t_kept), sizeof(m)); scat(m, " ms, held back ", sizeof(m)); snum(m, kb, sizeof(m)); scat(m, " KB, used MB ", sizeof(m)); snum(m, PMM::GetUsedFrames() >> 8, sizeof(m)); scat(m, ", free MB ", sizeof(m)); snum(m, PMM::GetFreeFrames() >> 8, sizeof(m));
    say("KEPT: ", m);
    write_story("the new kernel runs");
    note_line(true);
}

// what must not be interrupted
bool pressed() { static bool s = false; if (HotPanel::Pressed()) s = true; const bool r = s; if (!g_going) s = false; return r; }
void wait_for(const char* app) {
    char t[160];
    scpy(t, app, sizeof(t)); scat(t, " is still open. Answer its question, or stop the swap.", sizeof(t));
    HotPanel::Show(HotPanel::BUSY, "Waiting for a program", t, "Stop", 0, 0);
}
void call_off(const char* why, bool bring_back) {
    say("called off: ", why);
    HotCare::Write("stop", st()->img[st()->next & 1].build, 0, st()->what, why);
    story_off(why);
    if (!(st()->flags & HOT_F_ALONE)) HotPanel::Show(HotPanel::BAD, "The kernel stays as it is", why, "OK", 8, 0);
    else HotPanel::Hide();
    if (bring_back) KSwap::SessionRestore();
    KSwap::SessionForget();
    Cancelled();
    (void)pressed();
}
// nobody was asked: it waits until the moment is good, half a day at most
char g_waits_for[200];
volatile bool g_waiting = false, g_cancel = false;
bool wait_for_moment() {
    char why[200];
    __atomic_store_n(&g_waiting, true, __ATOMIC_RELEASE);
    const uint64_t t0 = Timer::GetRealMs64();
    bool said = false, go = false;
    for (;;) {
        if (__atomic_load_n(&g_cancel, __ATOMIC_ACQUIRE)) { scpy(why, "called back before it began", sizeof(why)); break; }
        if (HotCare::Held(why, sizeof(why))) break;
        if (!HotCare::Wait(true, why, sizeof(why))) { go = true; break; }
        scpy(g_waits_for, why, sizeof(g_waits_for));
        if (!said) { said = true; say("waits: ", why); }
        if (Timer::GetRealMs64() - t0 > 12ull * 3600 * 1000) { scat(why, ", for twelve hours", sizeof(why)); break; }
        for (int i = 0; i < 50 && !__atomic_load_n(&g_cancel, __ATOMIC_ACQUIRE); i++) Scheduler::SleepMs(100);
    }
    __atomic_store_n(&g_waiting, false, __ATOMIC_RELEASE);
    g_waits_for[0] = 0;
    if (!go) call_off(why, false);
    return go;
}
// the steps from a user's yes to the restart sequence.
void going() {
    if (st()->flags & HOT_F_ALONE) {
        if (!wait_for_moment()) goto end;
        // the screen may have changed while it waited
        char why[200];
        if (!screen_now(why, sizeof(why)) || !start_info(st()->running & 1, "", why, sizeof(why)) || !start_info(st()->next & 1, g_extra, why, sizeof(why))) { call_off(why, false); goto end; }
    }
    HotPanel::Show(HotPanel::BUSY, "A new kernel takes over", "Programs close and come back, files are saved.", "Stop", 0, g_wait_ms);
    for (uint32_t t = 0; t < g_wait_ms; t += 50) {
        if (pressed()) { call_off("You pressed Stop. Nothing was changed.", false); goto end; }
        Scheduler::SleepMs(50);
    }
    {
        char why[200];
        if (HotCare::Held(why, sizeof(why)) || HotCare::Wait(false, why, sizeof(why))) { call_off(why, false); goto end; }
        st()->t_asked = rdtsc();
        HotPanel::Show(HotPanel::BUSY, "A new kernel takes over", "Programs are closing.", "Stop", 0, 0);
        if (!KSwap::SessionSave(pressed, wait_for, why, sizeof(why)) || pressed()) { call_off(pressed() ? "You pressed Stop. The programs come back." : why, true); goto end; }
    }
    Scheduler::SleepMs(450);                            // the last window has faded away
    HotPanel::Show(HotPanel::BUSY, "The new kernel starts", "The picture stands still for a few seconds.", "", 0, 0);
    for (int i = 0; i < 40 && !HotPanel::OnScreen(); i++) Scheduler::SleepMs(20);
    st()->flags &= HOT_F_ALONE;
    DiskLog::PrepareTrialLog();                          // the new kernel's log does not go over this one's
    if (ScreenPower::IsOff()) st()->flags |= HOT_F_DARK;
    if (LockScreen::IsUp() || (ScreenPower::IsOff() && ScreenPower::LocksWhenOff())) st()->flags |= HOT_F_LOCKED;
    HoldPicture(true);
    __atomic_store_n(&g_handover, true, __ATOMIC_RELEASE);
    story_started();
    if (!PowerManager::Request(PowerManager::ACTION_RESTART, "kernel swap")) call_off("A restart is already under way.", true);
end:
    for (;;) Scheduler::SleepMs(600000);
}
// checks, then hands over to the worker. nothing is closed when this says no
bool start(const char* what, char* why, int max, bool alone, const char* words) {
    if (__atomic_load_n(&g_waiting, __ATOMIC_ACQUIRE)) {          // a newer one takes the place of the one that waits
        g_cancel = true;
        for (int i = 0; i < 100 && __atomic_load_n(&g_going, __ATOMIC_ACQUIRE); i++) Scheduler::SleepMs(50);
    }
    if (HotCare::Held(why, max)) return false;
    if (__atomic_exchange_n(&g_going, true, __ATOMIC_ACQ_REL)) { scpy(why, "a swap is under way", max); return false; }
    g_cancel = false;
    bool ok = !PowerManager::Busy() && !KSwap::Busy();
    if (!ok) scpy(why, "another swap or a restart is under way", max);
    if (ok && alone && HotCare::FailsInARow() >= 2) {
        scpy(why, "the last two swaps failed. No more without the owner: leave a note for them, `kwork swap release` when they say go on", max);
        ok = false;
    }
    ok = ok && (alone || !HotCare::Wait(false, why, max)) && prepare(what, why, max);
    if (ok) {
        HotState* s = st();
        const HotImage& m = s->img[s->next & 1];
        if (!g_test && !seq(what, "back") && HotCare::FailedBefore(m.build, why, max)) ok = false;
        // nobody looks at it, so the machine itself must have seen it run
        else if (alone && !seq(what, "back") && !WorkGuest::Tried(m.build)) { scpy(why, "this kernel has not run in the test window since the PC started: kwork start, kwork test, then again", max); ok = false; }
    }
    if (ok) {
        HotState* s = st();
        s->test = g_test;
        s->t_asked = rdtsc();
        scpy(s->what, words ? words : "", sizeof(s->what));
        const char* u = UserManager::GetCurrentUserIndex() >= 0 ? UserManager::GetCurrentUsername() : LockScreen::Behind();
        s->signed_in = u && u[0];
        scpy(s->user, u ? u : "", sizeof(s->user));
        s->flags = alone ? HOT_F_ALONE : 0;
        // each one ends asleep: a swap is rare, and the next kernel does not know them
        ok = Scheduler::SpawnKernelProcess("hotgo", going, PRIO_NORMAL, 64, 256) != 0;
        if (!ok) scpy(why, "no worker process", max);
    }
    if (!ok) { g_going = false; say("not swapped: ", why); }
    return ok;
}
void start(const char* what) { char why[200]; if (!start(what, why, sizeof(why), false, "back to the kernel before")) HotPanel::Show(HotPanel::BAD, "The kernel stays as it is", why, "OK", 8, 0); }

// what a bad kernel may do, on purpose: kurono.hot.break= in a test
void breaks() {
    if (!g_break[0]) return;
    HotState* s = st();
    const uint32_t up = ms_between(s->t_kernel, rdtsc());
    if (Break("black") && g_desktop) {
        uint64_t fb; uint32_t pitch, w, h; uint8_t bpp;
        if (KernelPanic::GetFramebuffer(&fb, &pitch, &w, &h, &bpp)) __builtin_memset((void*)fb, 0, (uint64_t)pitch * h);
    }
    if (up < 10000) return;
    if (Break("panic10")) KernelPanic::KeBugCheckEx(0xE2, 0, 0, 0, 0, "a test: this kernel crashes after 10 s", __FILE__, __LINE__);
    if (Break("cli10")) __atomic_store_n(&g_spin, 1u, __ATOMIC_SEQ_CST);
}
void worker() {
    if (g_trial && Break("triple")) {
        struct __attribute__((packed)) { uint16_t l; uint64_t b; } none = { 0, 0 };
        asm volatile("lidt %0; int3" :: "m"(none));
    }
    if (g_trial) {
        const char *w[4] = { nullptr, nullptr, nullptr, nullptr };
        bool disk = false;
        HotPanel::Show(HotPanel::BUSY, "The new kernel proves itself", "Screen, keyboard, disk and processors are being checked.", "Go back", 0, st()->trial_ms);
        while (g_trial) {
            if (HotPanel::Pressed()) Fail(HOT_C_ASKED, "the owner pressed Go back");
            if (!disk) disk = see_disk(&w[0]);
            const bool in = see_input(&w[1]), scr = see_screen(&w[2]), cpu = see_cpus(&w[3]);
            breaks();
            WarmSwitch::WdtPet();   // the tco armed by the kernel before is still counting; this kernel's bss forgot it
            if (disk && in && scr && cpu) { kept(); break; }
            char m[160]; m[0] = 0;
            const bool ok[4] = { disk, in, scr, cpu };
            for (int i = 0; i < 4; i++) if (!ok[i] && w[i]) { if (m[0]) scat(m, ", ", sizeof(m)); scat(m, w[i], sizeof(m)); }
            scpy(g_missing, m[0] ? m : "the processors had not been watched for long enough", sizeof(g_missing));
            for (auto& p : w) p = nullptr;
            Scheduler::SleepMs(100);
        }
        char m[160];
        scpy(m, "Changed over in ", sizeof(m)); snum(m, ms_between(st()->t_asked, st()->t_desktop) / 1000, sizeof(m)); scat(m, ".", sizeof(m));
        snum(m, ms_between(st()->t_asked, st()->t_desktop) / 100 % 10, sizeof(m)); scat(m, " s. A restart of the PC takes the installed one.", sizeof(m));
        if (st()->flags & HOT_F_ALONE) HotPanel::Hide();       // the list in the Workshop window says it
        else HotPanel::Show(HotPanel::GOOD, "The new kernel runs", m, "Go back", 14, 0);
        KSwap::SessionRestore();
        if (st()->flags & HOT_F_DARK) ScreenPower::RequestOff("it was off before the kernel swap", false);
        const uint64_t t0 = Timer::GetRealMs64();
        scpy(g_missing, "it stood still", sizeof(g_missing));
        while (Timer::GetRealMs64() - t0 < WATCH_FOR_MS && !g_going) {
            const char* y = nullptr;
            breaks();
            if (HotPanel::Pressed()) { start("back"); break; }
            if (see_cpus(&y) && (ScreenPower::IsOff() || see_screen(&y))) push(st(), WATCH_MS);
            else if (y) scpy(g_missing, y, sizeof(g_missing));
            WarmSwitch::WdtPet();   // while this loop runs the kernel is alive, even if the screen check does not pass
            Scheduler::SleepMs(500);
        }
        stop_watch();
        if (!g_going) KSwap::SessionForget();
        say("the watch is over, this kernel stays");
    } else if (!g_warm) {
        after_reset();
    } else if (g_back) {
        HotState* s = st();
        while (!g_desktop) Scheduler::SleepMs(50);
        if (s->tco) { WarmSwitch::WdtArm(60); WarmSwitch::WdtDisarm(); s->tco = 0; }
        say("BACK: the old kernel runs again. ", cause_name(s->cause)); say("  ", s->reason);
        write_story("the old kernel is back");
        note_line(false);
        if (!(s->flags & HOT_F_ALONE)) HotPanel::Show(HotPanel::BAD, "The old kernel is back", s->reason, "OK", 20, 0);
        KSwap::SessionRestore();
        KSwap::SessionForget();
        if (s->flags & HOT_F_DARK) ScreenPower::RequestOff("it was off before the kernel swap", false);
        for (int i = 0; i < 200; i++) { if (HotPanel::Pressed()) { HotPanel::Hide(); break; } Scheduler::SleepMs(100); }
    }
    for (;;) Scheduler::SleepMs(60000);
}
}   // namespace

uint64_t BuildOf(const char* path) {
    uint8_t h[64], q[64];
    if (KVFS::ReadFileAt(path, 0, h, 64) != 64 || rd32(h) != 0x464C457Fu) return 0;
    const uint64_t sh = rd64(h + 40);
    for (uint32_t i = 0; i < rd16(h + 60) && i < 200; i++) {
        if (KVFS::ReadFileAt(path, (uint32_t)(sh + i * 64), q, 64) != 64) return 0;
        if (rd32(q + 4) != 1 || rd64(q + 16) != (uint64_t)kernel_text_start) continue;
        const uint64_t off = rd64(q + 24), len = rd64(q + 32);
        uint8_t* b = (uint8_t*)KernelHeap::Alloc(1u << 20);
        if (!b) return 0;
        uint64_t v = KPanicLog::OFFSET, at = 0;
        while (at < len) {
            const uint32_t want = len - at > (1u << 20) ? 1u << 20 : (uint32_t)(len - at);
            const int got = KVFS::ReadFileAt(path, (uint32_t)(off + at), b, want);
            if (got <= 0) { v = 0; break; }
            v = KPanicLog::Hash(b, (uint64_t)got, v); at += (uint64_t)got;
        }
        KernelHeap::Free(b);
        return v;
    }
    return 0;
}
bool Warm() { return g_warm; }
bool OnTrial() { return __atomic_load_n(&g_trial, __ATOMIC_ACQUIRE); }
bool Watched() { return OnTrial() || __atomic_load_n(&g_watch, __ATOMIC_ACQUIRE); }
bool Returned() { return g_back; }
bool Going() { return __atomic_load_n(&g_handover, __ATOMIC_ACQUIRE); }
void Cancelled() {
    story_off("the swap was called off");
    __atomic_store_n(&g_handover, false, __ATOMIC_RELEASE);
    __atomic_store_n(&g_going, false, __ATOMIC_RELEASE);
    g_picture = false;
}
// a normal restart or shutdown does not belong to a swap that still waits for a quiet moment.
void CancelWaiting() {
    if (!__atomic_load_n(&g_waiting, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&g_cancel, true, __ATOMIC_RELEASE);
    for (int i = 0; i < 50 && __atomic_load_n(&g_waiting, __ATOMIC_ACQUIRE); i++) Scheduler::SleepMs(20);
}
void HoldPicture(bool on) { g_picture = on; }
bool PictureHeld() { return g_picture; }
const char* SignedIn() { return g_warm && st()->signed_in && st()->user[0] ? st()->user : nullptr; }
bool WasLocked() { return g_warm && (st()->flags & HOT_F_LOCKED); }
bool Break(const char* name) { return g_break[0] && seq(g_break, name); }

void Early(uint64_t magic, uint64_t mbi) {
    if (magic != 0x36D76289) return;
    const uint8_t* b = (const uint8_t*)mbi;
    const uint32_t len = *(const uint32_t*)b;
    for (uint32_t at = 8; at + 8 <= len;) {
        const uint32_t type = *(const uint32_t*)(b + at), size = *(const uint32_t*)(b + at + 4);
        if (!type || size < 8) return;
        if (type == 1) {
            const char* cl = (const char*)(b + at + 8);
            char v[24];
            if (!word(cl, "kurono.hot=0x", v, sizeof(v))) return;
            uint64_t p = 0;
            for (int i = 0; v[i]; i++) p = p << 4 | (uint64_t)(v[i] <= '9' ? v[i] - '0' : v[i] - 'a' + 10);
            if (p < 0x100000 || p >= 0x100000000ull || (p & 4095)) return;
            HotState* s = (HotState*)p;
            // a word that somebody left on the command line is not enough
            if (s->magic != HOT_MAGIC || s->version != HOT_VERSION || s->phys != p || (s->phase != HOT_TRIAL && s->phase != HOT_BACK)) return;
            g_phys = p; g_warm = true; g_picture = true;
            PCI::SetLastBus((uint8_t)s->last_bus);
            if (s->phase == HOT_BACK) { g_back = true; return; }    // t_kernel is still the failed one's
            s->t_kernel = rdtsc();
            HotHold::Begin();
            g_trial = true;
            if (s->test) (void)word(cl, "kurono.hot.break=", g_break, sizeof(g_break));
            if (Break("fault0")) asm volatile("ud2");
            if (Break("hang0")) for (;;) asm volatile("cli; pause");
            return;
        }
        at += (size + 7) & ~7u;
    }
}
void ParseBoot(const char* cl) {
    char v[16];
    g_test = word(cl, "kurono.hot.test=1", v, sizeof(v));
    g_lowfull = word(cl, "kurono.hot.test.lowfull=1", v, sizeof(v));
    if (word(cl, "kurono.hot.test.wait=", v, sizeof(v))) { uint32_t n = 0; for (int i = 0; v[i] >= '0' && v[i] <= '9' && i < 5; i++) n = n * 10 + (uint32_t)(v[i] - '0'); g_wait_ms = n; }
    if (word(cl, "kurono.hot.test.secs=", v, sizeof(v))) { uint32_t n = 0; for (int i = 0; v[i] >= '0' && v[i] <= '9' && i < 4; i++) n = n * 10 + (uint32_t)(v[i] - '0'); if (n >= 5) g_trial_ms = n * 1000; }
}

void NoteDesktop() {
    if (g_desktop) return;
    g_desktop = true;
    if (g_warm) { st()->t_desktop = rdtsc(); say("desktop"); }
    if (g_trial && Break("gui")) for (;;) asm volatile("sti; pause");
}
// taken while there is some: programs can fill the low 4 gb within a minute, so a
// swap needing 320 kb would otherwise be refused even with 29 gb free.
void Reserve() {
    char why[96];
    if (!g_phys && !make_block(why, sizeof(why))) say("no block for a swap at the start: ", why);
}
void StartWorker() {
    if (g_trial && Break("boot")) for (;;) asm volatile("sti; pause");
    // the tco watchdog the kernel before armed is still running, but this kernel's bss does not
    // know it: adopt it (its registers are detected again) or it resets the pc after a swap.
    if (g_warm && st()->tco) WarmSwitch::WdtArm(20);
    if (g_warm || story_unfinished()) Scheduler::SpawnKernelProcess("hotswap", worker, PRIO_HIGH, 64, 256);
}

__attribute__((target("general-regs-only"))) void Fail(uint32_t cause, const char* why) {
    if (!OnTrial() && !__atomic_load_n(&g_watch, __ATOMIC_ACQUIRE)) return;
    asm volatile("cli");
    if (__atomic_exchange_n(&g_failing, 1u, __ATOMIC_ACQ_REL)) {
        if (__atomic_load_n(&g_enter, __ATOMIC_ACQUIRE) && SMP::CpuIndex() == 0) enter_keeper();
        for (;;) asm volatile("pause");                 // another cpu does it, and ends with this one
    }
    HotState* s = st();
    s->cause = cause;
    scpy(s->reason, why, sizeof(s->reason));
    s->t_back = rdtsc();
    s->phase = HOT_BACK; s->next = s->running ^ 1; s->backs++;
    // its last words, read without a lock
    const uint64_t tot = SerialLogger::StreamTotal(), n = tot > HOT_LOG_BYTES ? HOT_LOG_BYTES : tot;
    s->log_len = SerialLogger::StreamRead(tot - n, (char*)PMM::PhysToVirt(g_phys + HOT_OFF_LOG), (uint32_t)n);
    SerialLogger::SetPanicRaw(true);
    SerialLogger::Log("[hot] GOING BACK: "); SerialLogger::Log(s->reason); SerialLogger::Log("\r\n");
    KernelPanic::RestoreDisplay();
    leave();
    HAL::PanicReset();
}
__attribute__((target("general-regs-only"))) void Tick(uint32_t cpu) {
    if (cpu < SMP_MAX_CPUS) g_ticks[cpu] = g_ticks[cpu] + 1;
    if (__builtin_expect(g_vmx_out, 0)) VMM::VMXOff();     // each processor for itself
    if (__builtin_expect(!g_trial && !g_watch, 1)) return;
    if (cpu < SMP_MAX_CPUS) g_tick_at[cpu] = rdtsc();
    if (__builtin_expect(g_break[0] != 0, 0) && cpu < SMP_MAX_CPUS && g_ticks[cpu] > 5) {
        const bool spin = g_spin || Break("cliall") || (Break("cli0") && !cpu) || (Break("cli1") && cpu == 1);
        if (spin) for (;;) asm volatile("cli; pause");
        if (Break("appanic") && cpu == 1) KernelPanic::KeBugCheckEx(0xE2, 0, 0, 0, 0, "a test: a crash on the second processor", __FILE__, __LINE__);
    }
    const uint64_t d = st()->deadline;
    if (!d || rdtsc() < d) return;
    char m[220];
    scpy(m, g_watch ? "it stopped working after it had proved itself: " : "it did not prove itself in time: ", sizeof(m)); scat(m, g_missing, sizeof(m));
    for (uint32_t i = 0; i < SMP::CpuCount() && i < SMP_MAX_CPUS; i++)     // who has not ticked for two seconds
        if (g_tick_at[i] && rdtsc() - g_tick_at[i] > st()->tsc_ms * 2000) { scat(m, ", processor ", sizeof(m)); snum(m, i, sizeof(m)); scat(m, " hangs with interrupts off", sizeof(m)); }
    Fail(HOT_C_DEADLINE, m);
}
__attribute__((target("general-regs-only"))) bool OnNmi(InterruptFrame* f) {
    if (__builtin_expect(!g_phys, 1)) return false;
    if (SMP::CpuIndex() != 0) return false;
    if (__atomic_load_n(&g_enter, __ATOMIC_ACQUIRE)) enter_keeper();
    if (!g_trial && !g_watch) return false;
    const uint64_t d = st()->deadline;
    if (!d || rdtsc() < d) return false;
    char m[220];
    scpy(m, "it hung with interrupts off, the first processor at ", sizeof(m)); shex(m, f->rip, sizeof(m));
    Fail(HOT_C_ALARM, m);
    return true;
}

// the end of the restart sequence: programs are closed, files are saved
bool Go() {
    if (!Going()) return false;
    HotState* s = st();
    // a failure here ends in a normal restart: last.txt must not stay "started, not finished" on
    // the disk the next start reads. the volumes were already unmounted.
    auto no = [&](const char* why) {
        say(why);
        bool remounted = false;
        if (!DataFs::Mounted() && DataFs::ModeForThisBoot() == DataFs::EXT4) {
            const DataFs::VolumeInfo* v = DataFs::Find();
            if (v && v->found && DataFs::MountVolume() == 0) remounted = true;
        }
        story_off(why);
        if (DataFs::Active() || PersistStore::Available()) PersistStore::SaveTree();
        DiskLog::Flush();
        NVMe::Flush();
        if (remounted) DataFs::UnmountAll();
        Cancelled();
        return false;
    };
    s->t_go = rdtsc();
    s->tsc_ms = CPUDetect::GetInfo().frequency.tsc_frequency / 1000;
    if (s->tsc_ms < 100000) return no("no clock to measure with");
    if (g_test && seq(s->what, "gofail")) return no("a test: the swap cannot go on");
    if (!KldSupervisor::Hold(true, 15000)) return no("a driver container did not stop");
    // a guest ran before: a processor in vmx mode would not hear the INIT
    if (VMM::CpusIn()) {
        g_vmx_out = 1;
        for (int i = 0; i < 200 && VMM::CpusIn(); i++) Scheduler::SleepMs(10);
        if (VMM::CpusIn()) return no("a processor does not leave vmx mode");
    }
    DiskLog::Flush();
    NVMe::Flush();
    if (!note_disk(s)) return no("the disk cannot be read for the checksums");
    count_input(&s->keyboards, &s->pointers, &s->ps2);
    s->cpus = SMP::OnlineCount();
    s->nvtd = (uint32_t)KldIommu::VtdUnits(s->vtd, 8);
    KldIoApic::Ensure();
    for (s->nioapic = 0; s->nioapic < 8 && KldIoApic::BaseOf(s->nioapic); s->nioapic++) s->ioapic[s->nioapic] = KldIoApic::BaseOf(s->nioapic);
    find_alarm(s);
    say(s->alarm >= 0 ? "a board timer will watch the new kernel" : "NO board timer with messages here: a hang with interrupts off ends in a restart of the machine");
    s->tco = WarmSwitch::WdtArm(20) ? WarmSwitch::WdtPort() : 0;
    if (!s->tco) {
        // one that is not known to work is not left running: nobody would stop it later
        if (WarmSwitch::WdtArmed()) WarmSwitch::WdtDisarm();
        say("NO chipset watchdog here: when even an nmi is not served, only the power button helps");
    }
    E1000::Stop();
    USB::SleepStop();
    Ahci::SleepStop();
    NVMe::SleepStop();
    s->phase = HOT_GO; s->cause = 0; s->reason[0] = 0; s->log_len = 0; s->deadline = 0;
    s->t_jump = s->t_kernel = s->t_desktop = s->t_kept = s->t_back = 0;
    say("leaving for ", s->img[s->next & 1].name);
    SerialLogger::FlushAll();
    leave();
    return false;
}

int Command(int argc, const char** argv, char* out, int mx) {
    const char* sub = argc >= 1 ? argv[0] : "";
    out[0] = 0;
    if (seq(sub, "status")) {
        char held[240];
        if (HotCare::Held(held, sizeof(held))) { scat(out, held, mx); scat(out, "\n", mx); }
        if (__atomic_load_n(&g_waiting, __ATOMIC_ACQUIRE)) { scat(out, "a swap waits: ", mx); scat(out, g_waits_for, mx); scat(out, "\n", mx); }
        if (!g_phys || (!g_warm && !st()->img[0].valid && !st()->img[1].valid)) { scat(out, "no kernel was swapped since this start\n", mx); return 0; }
        HotState* s = st();
        const uint32_t me = s->running & 1;
        scat(out, "running: ", mx); scat(out, s->img[me].name, mx); scat(out, OnTrial() ? " (on trial: " : "", mx);
        if (OnTrial()) { scat(out, g_missing, mx); scat(out, ")", mx); }
        scat(out, "\n", mx);
        if (s->img[me ^ 1].valid) { scat(out, "kept in memory: ", mx); scat(out, s->img[me ^ 1].name, mx); scat(out, " (kos swap kernel back)\n", mx); }
        if (s->phase == HOT_BACK) { scat(out, "the last swap failed: ", mx); scat(out, cause_name(s->cause), mx); scat(out, ", ", mx); scat(out, s->reason, mx); scat(out, "\n", mx); }
        scat(out, "swaps: ", mx); snum(out, s->swaps, mx); scat(out, ", came back: ", mx); snum(out, s->backs, mx); scat(out, "\n", mx);
        return 0;
    }
    if (seq(sub, "list")) { if (!HotCare::List(out, mx, 40)) scpy(out, "no kernel was swapped yet\n", mx); return 0; }
    if (seq(sub, "hold")) return HotCare::Hold(argc - 1, argv + 1, out, mx);
    if (seq(sub, "release")) return HotCare::Release(out, mx);
    if (seq(sub, "cancel")) {
        const bool w = __atomic_load_n(&g_waiting, __ATOMIC_ACQUIRE);
        g_cancel = true;
        scpy(out, w ? "called back, nothing was changed\n" : "no swap was waiting\n", mx);
        return 0;
    }
    if (!sub[0]) { scpy(out, "kos swap kernel <file> [what changed] | back | status | list | cancel | hold [reason] [3h] | release\n", mx); return 2; }
    char words[120]; words[0] = 0;
    g_extra[0] = 0;
    for (int i = 1; i < argc; i++) {
        static const char b[] = "break=";
        int k = 0; while (b[k] && argv[i][k] == b[k]) k++;
        if (!b[k] && g_test) { scpy(g_extra, "kurono.hot.break=", sizeof(g_extra)); scat(g_extra, argv[i] + k, sizeof(g_extra)); continue; }
        if (words[0]) scat(words, " ", sizeof(words));
        scat(words, argv[i], sizeof(words));
    }
    char why[240];
    const bool alone = !HotCare::Asks() && HotCare::FromClaude();
    if (!start(sub, why, sizeof(why), alone, words)) { scpy(out, "not swapped: ", mx); scat(out, why, mx); scat(out, "\n", mx); return 1; }
    if (alone) {
        Scheduler::SleepMs(400);
        if (__atomic_load_n(&g_waiting, __ATOMIC_ACQUIRE) && g_waits_for[0]) {
            scpy(out, "it waits: ", mx); scat(out, g_waits_for, mx);
            scat(out, ".\nit goes by itself as soon as that is over. go on working, a newer kernel takes its place. kos swap kernel cancel calls it back.\n", mx);
            return 0;
        }
    }
    scpy(out, "the new kernel takes over in a few seconds. programs close; the windows of Kurono's own programs, this terminal and claude come back.\nafterwards: kos swap kernel status, and ~/.kurono/hotswap/last.txt\n", mx);
    return 0;
}
}
