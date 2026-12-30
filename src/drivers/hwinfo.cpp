#include "hwinfo.h"
#include "../kernel/pmm.h"
#include "serial.h"
#include "../drivers/disklog.h"
#include "usb.h"
#include "blockdev.h"
#include "display_mgr.h"
#include "../kernel/pci.h"
#include "../kernel/kld_broker.h"   // serialized pci config reads
#include "../proc/smp.h"
#include "../proc/scheduler.h"
#include "../net/tcpip.h"
#include "../fs/persist.h"
#include "../kernel/kdf.h"
#include "../virt/pci_passthrough.h"   // hwreport: reserved for a guest
#include "../system/kos.h"                // hwreport: boot cmdline (kurono.kld=auto)
#include "../kernel/kld_auto.h"   // KldAuto::TakesDevice: a device taken for a kld container is left alone
#include "../kernel/kld_iommu.h"

// see hwinfo.h. everything here only reads hardware state; nothing is
// configured or written.

namespace {
    volatile uint64_t g_kbd_ps2 = 0, g_kbd_usb = 0, g_mouse_ev = 0, g_mouse_usb = 0;
    volatile uint32_t g_sc_logged = 0;
    volatile uint64_t g_polls = 0;

    void log_hex(uint64_t v, int digits) {
        static const char* hx = "0123456789ABCDEF";
        char b[20]; int n = 0;
        for (int i = digits - 1; i >= 0; i--) b[n++] = hx[(v >> (i * 4)) & 0xF];
        b[n] = 0;
        SerialLogger::Log(b);
    }
    void log_u(uint64_t v) {
        char b[24]; int n = 0;
        if (v == 0) b[n++] = '0';
        char t[24]; int k = 0;
        while (v) { t[k++] = (char)('0' + v % 10); v /= 10; }
        while (k) b[n++] = t[--k];
        b[n] = 0;
        SerialLogger::Log(b);
    }

    // a DumpInfo-style text block, one log line per '\n'.
    void log_block(const char* tag, const char* text) {
        char line[200]; int n = 0;
        for (const char* p = text; ; p++) {
            if (*p == '\n' || *p == 0 || n == (int)sizeof(line) - 1) {
                line[n] = 0;
                if (n) { SerialLogger::Log(tag); SerialLogger::Log(line); SerialLogger::Log("\r\n"); }
                n = 0;
                if (*p == 0) break;
                if (*p != '\n') line[n++] = *p;
                continue;
            }
            if (*p != '\r') line[n++] = *p;
        }
    }

    const char* pci_class_name(uint8_t cls, uint8_t sub, uint8_t pif) {
        switch (cls) {
            case 0x01:
                if (sub == 0x08) return "nvme storage";
                if (sub == 0x06) return "sata/ahci";
                return "storage";
            case 0x02: return sub == 0x80 ? "network (other, e.g. wifi)" : "ethernet";
            case 0x03: return sub == 0x00 ? "vga display" : sub == 0x02 ? "3d display (gpu)" : "display";
            case 0x04: return sub == 0x03 ? "hd audio" : "multimedia";
            case 0x05: return "memory controller";
            case 0x06:
                if (sub == 0x00) return "host bridge";
                if (sub == 0x01) return "isa/lpc bridge";
                if (sub == 0x04) return "pci bridge / root port";
                return "bridge";
            case 0x07: return "serial/comm controller";
            case 0x08: return "system peripheral";
            case 0x09: return "input controller";
            case 0x0C:
                if (sub == 0x03) {
                    if (pif == 0x30) return "usb xhci";
                    if (pif == 0x20) return "usb ehci";
                    if (pif == 0x40) return "usb4/thunderbolt";
                    return "usb";
                }
                if (sub == 0x05) return "smbus";
                if (sub == 0x80) return "serial bus (i2c/spi, touchpad lives here)";
                if (sub == 0x0A) return "thunderbolt";
                return "serial bus";
            case 0x0D: return "wireless";
            case 0x10: return "encryption";
            case 0x11: return "signal processing (thermal/telemetry)";
            case 0x12: return "processing accelerator (npu)";
            case 0x13: return "non-essential instrumentation";
            default:   return "other";
        }
    }

    void dump_cpu() {
        uint32_t r[12];
        for (uint32_t i = 0; i < 3; i++) {
            uint32_t a, b, c, d;
            __asm__ __volatile__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000002u + i), "c"(0));
            r[i * 4 + 0] = a; r[i * 4 + 1] = b; r[i * 4 + 2] = c; r[i * 4 + 3] = d;
        }
        char brand[49];
        for (int i = 0; i < 48; i++) brand[i] = ((const char*)r)[i];
        brand[48] = 0;
        const char* bp = brand; while (*bp == ' ') bp++;
        SerialLogger::Log("[hw] cpu: "); SerialLogger::Log(bp);
        SerialLogger::Log(" | logical "); log_u(SMP::CpuCount());
        SerialLogger::Log(" online "); log_u(SMP::OnlineCount());
        SerialLogger::Log("\r\n");
    }

    // every config read takes the kld broker's cf8/cfc lock: this scan runs
    // from the disklog worker while a kld container may be probing, and the
    // unlocked two-step port protocol corrupted both sides.
    uint32_t cfg32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off) {
        return KldBroker::CfgRead32Locked(bus, dev, fn, off);
    }
    uint16_t cfg16(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off) {
        return (uint16_t)(cfg32(bus, dev, fn, (uint8_t)(off & 0xFC)) >> ((off & 2) * 8));
    }

    // this reads a bridge's bus range, link state, slot presence and power state,
    // which tells a link that never trained from a card present but silent.
    void dump_bridge(uint8_t bus, uint8_t dev, uint8_t fn) {
        uint32_t bn = cfg32(bus, dev, fn, 0x18);
        SerialLogger::Log("[hw]      bridge sec="); log_hex((bn >> 8) & 0xFF, 2);
        SerialLogger::Log(" sub="); log_hex((bn >> 16) & 0xFF, 2);
        uint16_t st = cfg16(bus, dev, fn, 0x06);
        if (st & 0x10) {
            uint8_t p = (uint8_t)cfg32(bus, dev, fn, 0x34) & 0xFC;
            for (int guard = 0; p >= 0x40 && guard < 48; guard++) {
                uint32_t h = cfg32(bus, dev, fn, p);
                uint8_t id = (uint8_t)h;
                if (id == 0x01) {           // power management
                    uint16_t pmcsr = cfg16(bus, dev, fn, (uint8_t)(p + 4));
                    SerialLogger::Log(" pm=D"); log_u(pmcsr & 3);
                } else if (id == 0x10) {    // pci express
                    uint16_t caps = (uint16_t)(h >> 16);
                    uint16_t lctl = cfg16(bus, dev, fn, (uint8_t)(p + 0x10));
                    uint16_t lsta = cfg16(bus, dev, fn, (uint8_t)(p + 0x12));
                    SerialLogger::Log(" link="); SerialLogger::Log((lsta & 0x2000) ? "up" : "down");
                    SerialLogger::Log(" gen"); log_u(lsta & 0xF);
                    SerialLogger::Log(" x"); log_u((lsta >> 4) & 0x3F);
                    if (lctl & 0x10) SerialLogger::Log(" DISABLED");
                    if (lsta & 0x0800) SerialLogger::Log(" training");
                    if (caps & 0x0100) {    // slot implemented
                        uint16_t ssta = cfg16(bus, dev, fn, (uint8_t)(p + 0x1A));
                        SerialLogger::Log(" slot="); SerialLogger::Log((ssta & 0x40) ? "card" : "empty");
                        uint16_t sctl = cfg16(bus, dev, fn, (uint8_t)(p + 0x18));
                        if (sctl & 0x0400) SerialLogger::Log(" slotpower=off");
                    }
                }
                p = (uint8_t)(h >> 8) & 0xFC;
            }
        }
        SerialLogger::Log("\r\n");
    }

    void dump_pci() {
        int n = 0;
        for (int bus = 0; bus < 256; bus++) {
            Scheduler::CondResched();   // 256 buses of port reads held the cpu 250-430 ms
            for (int dev = 0; dev < 32; dev++) {
                uint8_t hdr0 = (uint8_t)(cfg32((uint8_t)bus, (uint8_t)dev, 0, 0x0C) >> 16);
                int fns = (hdr0 & 0x80) ? 8 : 1;
                for (int fn = 0; fn < fns; fn++) {
                    uint16_t ven = (uint16_t)cfg32((uint8_t)bus, (uint8_t)dev, (uint8_t)fn, 0x00);
                    if (ven == 0xFFFF || ven == 0x0000) { if (fn == 0) break; continue; }
                    uint16_t did = (uint16_t)(cfg32((uint8_t)bus, (uint8_t)dev, (uint8_t)fn, 0x00) >> 16);
                    uint32_t cc  = cfg32((uint8_t)bus, (uint8_t)dev, (uint8_t)fn, 0x08);
                    uint8_t cls = (uint8_t)(cc >> 24), sub = (uint8_t)(cc >> 16), pif = (uint8_t)(cc >> 8);
                    uint8_t hdr = (uint8_t)(cfg32((uint8_t)bus, (uint8_t)dev, (uint8_t)fn, 0x0C) >> 16) & 0x7F;
                    uint16_t cmd = (uint16_t)cfg32((uint8_t)bus, (uint8_t)dev, (uint8_t)fn, 0x04);
                    SerialLogger::Log("[hw] pci ");
                    log_hex((uint64_t)bus, 2); SerialLogger::Log(":"); log_hex((uint64_t)dev, 2);
                    SerialLogger::Log("."); log_hex((uint64_t)fn, 1);
                    SerialLogger::Log(" "); log_hex(ven, 4); SerialLogger::Log(":"); log_hex(did, 4);
                    SerialLogger::Log(" class "); log_hex(cls, 2); log_hex(sub, 2); log_hex(pif, 2);
                    SerialLogger::Log(" cmd="); log_hex(cmd, 4);
                    SerialLogger::Log(" "); SerialLogger::Log(pci_class_name(cls, sub, pif));
                    SerialLogger::Log("\r\n");
                    if (hdr == 1) dump_bridge((uint8_t)bus, (uint8_t)dev, (uint8_t)fn);
                    if (hdr == 0) {
                        for (int b = 0; b < 6; b++) {
                            uint32_t lo = cfg32((uint8_t)bus, (uint8_t)dev, (uint8_t)fn, (uint8_t)(0x10 + b * 4));
                            if (lo == 0) continue;
                            bool io = lo & 1;
                            bool is64 = !io && ((lo >> 1) & 3) == 2;
                            uint64_t addr = io ? (lo & ~3u) : (lo & ~0xFu);
                            if (is64 && b < 5) {
                                uint32_t hi = cfg32((uint8_t)bus, (uint8_t)dev, (uint8_t)fn, (uint8_t)(0x10 + (b + 1) * 4));
                                addr |= (uint64_t)hi << 32;
                            }
                            SerialLogger::Log("[hw]      bar"); log_u((uint64_t)b);
                            SerialLogger::Log(io ? " io  0x" : (is64 ? " m64 0x" : " m32 0x"));
                            log_hex(addr, is64 ? 16 : 8);
                            SerialLogger::Log("\r\n");
                            if (is64) b++;
                        }
                    }
                    n++;
                }
            }
        }
        SerialLogger::Log("[hw] pci functions: "); log_u((uint64_t)n); SerialLogger::Log("\r\n");
    }

    void dump_ps2() {
        uint8_t st;
        __asm__ __volatile__("inb $0x64, %0" : "=a"(st));
        SerialLogger::Log("[hw] i8042 (ps/2) status=0x"); log_hex(st, 2);
        SerialLogger::Log(st == 0xFF ? " -> no legacy ps/2 controller\r\n"
                                     : " -> ps/2 controller present\r\n");
    }
}

void HwInfo::NoteScancode(uint8_t sc) {
    __atomic_add_fetch(&g_kbd_ps2, 1, __ATOMIC_RELAXED);
    // the first few raw scancodes, so the log proves which keys arrived.
    if (__atomic_add_fetch(&g_sc_logged, 1, __ATOMIC_RELAXED) <= 24) {
        SerialLogger::Log("[input] ps2 scancode 0x"); log_hex(sc, 2); SerialLogger::Log("\r\n");
    }
}
void HwInfo::NoteUsbKeyboard() {
    if (__atomic_add_fetch(&g_kbd_usb, 1, __ATOMIC_RELAXED) <= 8)
        SerialLogger::Log("[input] usb keyboard report\r\n");
}
void HwInfo::NotePoll() { __atomic_add_fetch(&g_polls, 1, __ATOMIC_RELAXED); }
void HwInfo::NoteMouseEvent() { __atomic_add_fetch(&g_mouse_ev, 1, __ATOMIC_RELAXED); }
void HwInfo::NoteUsbMouse() {
    if (__atomic_add_fetch(&g_mouse_usb, 1, __ATOMIC_RELAXED) <= 8)
        SerialLogger::Log("[input] usb mouse report\r\n");
}

// intel display engine, read only (8086:7D67, display ver 14); no register is written.
// power wells 0x45400 (REQ and STATE shift by idx*2), PW_2 idx 1, PW_A..D idx 5..8,
// DC_STATE_EN 0x45504. per pipe n (stride 0x1000): HTOTAL 0x60000 HBLANK 0x60004
// HSYNC 0x60008 VTOTAL 0x6000c VBLANK 0x60010 VSYNC 0x60014 PIPESRC 0x6001c
// TRANS_DDI_FUNC_CTL 0x60400 TRANSCONF 0x70008 PLANE_CTL_1 0x70180 STRIDE 0x70188
// POS 0x7018c SIZE 0x70190 SURF 0x7019c; DDI_BUF_CTL 0x64000 + 0x100*port, only while STATE.
namespace {
    volatile uint8_t* g_idisp = nullptr;
    uint64_t g_idisp_bar = 0;
    inline uint32_t idr(uint32_t off) { return *(volatile uint32_t*)(g_idisp + off); }

    void idisp_hex(const char* name, uint32_t v) {
        SerialLogger::Log(name); SerialLogger::Log("=0x"); log_hex(v, 8); SerialLogger::Log(" ");
    }

    bool idisp_kdf_init() {
        if (!g_idisp_bar) return false;
        if (!g_idisp) {   // map once; the inventory runs twice per boot
            void* win = KDF::MapMMIO(g_idisp_bar, 0x80000ULL);   // 512 KB: display regs live below 0x7c000
            if (!win) { SerialLogger::Log("[idisp] MapMMIO failed\r\n"); return false; }
            g_idisp = (volatile uint8_t*)win;
        }
        const uint32_t ctl1 = idr(0x45400), ctl2 = idr(0x45404), ctl3 = idr(0x45408), ctl4 = idr(0x4540C);
        const uint32_t dc = idr(0x45504);
        SerialLogger::Log("[idisp] power wells: ");
        idisp_hex("CTL1", ctl1); idisp_hex("CTL2", ctl2); idisp_hex("CTL3", ctl3); idisp_hex("CTL4", ctl4);
        idisp_hex("DC_STATE_EN", dc);
        SerialLogger::Log("\r\n");
        const bool pw2 = (ctl2 & (1u << (1 * 2))) != 0;   // PW_2 state
        SerialLogger::Log("[idisp] PW_2 state="); log_u(pw2 ? 1 : 0);
        for (int p = 0; p < 4; p++) {
            SerialLogger::Log(" PW_"); SerialLogger::Log(p == 0 ? "A" : p == 1 ? "B" : p == 2 ? "C" : "D");
            SerialLogger::Log("="); log_u((ctl2 & (1u << ((5 + p) * 2))) ? 1 : 0);
        }
        SerialLogger::Log("\r\n");
        for (int p = 0; p < 4; p++) {
            const char pn = (char)('A' + p);
            bool pw = pw2 && (ctl2 & (1u << ((5 + p) * 2)));
            if (!pw) {
                SerialLogger::Log("[idisp] pipe "); char s[2] = { pn, 0 }; SerialLogger::Log(s);
                SerialLogger::Log(": power well off, registers not read\r\n");
                continue;
            }
            const uint32_t b = (uint32_t)p * 0x1000u;
            uint32_t conf = idr(0x70008 + b), htot = idr(0x60000 + b), vtot = idr(0x6000c + b);
            uint32_t src = idr(0x6001c + b), pctl = idr(0x70180 + b), surf = idr(0x7019c + b);
            uint32_t strd = idr(0x70188 + b), psz = idr(0x70190 + b), ppos = idr(0x7018c + b);
            uint32_t ddif = idr(0x60400 + b);
            char s[2] = { pn, 0 };
            SerialLogger::Log("[idisp] pipe "); SerialLogger::Log(s);
            SerialLogger::Log(": active="); log_u(((conf >> 30) & 1) && ((conf >> 31) & 1) ? 1 : 0);
            SerialLogger::Log(" hactive="); log_u((htot & 0xFFFF) + 1);
            SerialLogger::Log(" htotal="); log_u(((htot >> 16) & 0xFFFF) + 1);
            SerialLogger::Log(" vactive="); log_u((vtot & 0xFFFF) + 1);
            SerialLogger::Log(" vtotal="); log_u(((vtot >> 16) & 0xFFFF) + 1);
            SerialLogger::Log(" pipesrc="); log_u(((src >> 16) & 0xFFFF) + 1);
            SerialLogger::Log("x"); log_u((src & 0xFFFF) + 1);
            SerialLogger::Log(" "); idisp_hex("TRANSCONF", conf);
            SerialLogger::Log("\r\n[idisp]   plane1: enabled="); log_u((pctl >> 31) & 1);
            SerialLogger::Log(" "); idisp_hex("CTL", pctl); idisp_hex("SURF", surf);
            SerialLogger::Log("stride_x64="); log_u(strd & 0xFFF);
            SerialLogger::Log(" size="); log_u((psz & 0xFFFF) + 1);
            SerialLogger::Log("x"); log_u(((psz >> 16) & 0xFFFF) + 1);
            SerialLogger::Log(" pos="); log_u(ppos & 0xFFFF); SerialLogger::Log(","); log_u((ppos >> 16) & 0xFFFF);
            SerialLogger::Log("\r\n[idisp]   transcoder ddi: enabled="); log_u((ddif >> 31) & 1);
            SerialLogger::Log(" port="); log_u(((ddif >> 27) & 0xF) ? ((ddif >> 27) & 0xF) - 1 : 0);
            SerialLogger::Log(" mode="); log_u((ddif >> 24) & 7);
            SerialLogger::Log("(0=hdmi 1=dvi 2=dp-sst 3=dp-mst) "); idisp_hex("FUNC_CTL", ddif);
            SerialLogger::Log("\r\n");
        }
        if (pw2) {
            for (int d = 0; d < 5; d++) {
                uint32_t bc = idr(0x64000 + (uint32_t)d * 0x100u);
                SerialLogger::Log("[idisp] ddi "); log_u((uint64_t)d);
                SerialLogger::Log(": enabled="); log_u((bc >> 31) & 1);
                SerialLogger::Log(" idle="); log_u((bc >> 7) & 1);
                SerialLogger::Log(" "); idisp_hex("BUF_CTL", bc);
                SerialLogger::Log("\r\n");
            }
        }
        return true;
    }
}

void HwInfo::DumpIntelDisplay() {
    // find 8086:7d67 on the first few buses (the igpu is 00:02.0 on every client part)
    // config reads go through the kld broker lock, like dump_pci.
    for (int bus = 0; bus < 4; bus++) {
        for (int dev = 0; dev < 32; dev++) {
            uint32_t id = cfg32((uint8_t)bus, (uint8_t)dev, 0, 0x00);
            if ((id & 0xFFFF) != 0x8086 || (id >> 16) != 0x7D67) continue;
            if (KldAuto::TakesDevice((uint8_t)bus, (uint8_t)dev, 0, 0x8086, 0x7D67)) continue;   // kld owns it
            uint32_t bar0 = cfg32((uint8_t)bus, (uint8_t)dev, 0, 0x10);
            uint32_t bar1 = cfg32((uint8_t)bus, (uint8_t)dev, 0, 0x14);
            uint16_t cmd = (uint16_t)cfg32((uint8_t)bus, (uint8_t)dev, 0, 0x04);
            SerialLogger::Log("[idisp] intel 8086:7d67 at "); log_u((uint64_t)bus);
            SerialLogger::Log(":"); log_u((uint64_t)dev); SerialLogger::Log(".0 cmd=0x"); log_hex(cmd, 4);
            if ((bar0 & 1) || ((bar0 >> 1) & 3) != 2) {
                SerialLogger::Log(" BAR0 is not a 64-bit memory bar, skipping\r\n");
                return;
            }
            g_idisp_bar = ((uint64_t)bar1 << 32) | (bar0 & ~0xFULL);
            SerialLogger::Log(" BAR0=0x"); log_hex(g_idisp_bar, 16);
            if (!(cmd & 2) || !g_idisp_bar) { SerialLogger::Log(" memory decode off, skipping\r\n"); return; }
            SerialLogger::Log("\r\n");
            static int s_id = -1;
            if (s_id < 0) s_id = KDF::RegisterDriver("idisp_ro", &idisp_kdf_init);
            if (s_id < 0) { SerialLogger::Log("[idisp] kdf unavailable, no dump\r\n"); return; }
            KDF::Start(s_id);
            return;
        }
    }
    SerialLogger::Log("[idisp] no 8086:7d67 present (nothing to dump)\r\n");
}


// `kos hwreport`
// one stable text report: summary, every pci function with the path that claims
// it, usb devices, acpi tables. tools/hwreport/linux-hwreport.sh prints the same
// lines from a Linux live system so the two can be diffed. keep both in step and
// bump the format number in the first comment line when a line changes.
namespace {
    struct Rep {
        char* b; int p; int cap;
        void c(char ch) { if (p < cap - 1) { b[p++] = ch; b[p] = 0; } }
        void s(const char* t) { while (t && *t) c(*t++); }
        void hex(uint64_t v, int digits) {
            static const char* hx = "0123456789abcdef";
            for (int i = digits - 1; i >= 0; i--) c(hx[(v >> (i * 4)) & 0xF]);
        }
        void dec(uint64_t v) {
            char t[24]; int k = 0;
            if (!v) t[k++] = '0';
            while (v) { t[k++] = (char)('0' + v % 10); v /= 10; }
            while (k) c(t[--k]);
        }
    };

    struct PciRow {
        uint8_t bus, dev, fn, hdr;
        uint16_t ven, did, sven, sdid;
        uint32_t cc;          // 24 bit class code (class, subclass, prog-if)
    };
    constexpr int REP_MAX_PCI = 512;
    PciRow g_rep_pci[REP_MAX_PCI];
    volatile uint32_t g_rep_busy;

    int rstr_cmp(const char* a, const char* b) {
        while (*a && *a == *b) { a++; b++; }
        return (int)(uint8_t)*a - (int)(uint8_t)*b;
    }

    // what a native kurono driver takes by the same id/class test the driver
    // itself uses (ahci.cpp, nvme.cpp, usb.cpp, hda.cpp, ac97.cpp, e1000.cpp,
    // igc.cpp, wifi_dev.cpp, gpu_probe.cpp). null = no native driver wants it.
    const char* native_pci_name(uint16_t ven, uint16_t did, uint32_t cc) {
        uint8_t cls = (uint8_t)(cc >> 16), sub = (uint8_t)(cc >> 8), pif = (uint8_t)cc;
        if (cls == 0x01 && sub == 0x08 && pif == 0x02) return "nvme";
        if (cls == 0x01 && sub == 0x06 && pif == 0x01) return "ahci";
        if (cls == 0x0C && sub == 0x03 && pif == 0x30) return "xhci";
        if (cls == 0x04 && sub == 0x03) return "hda";
        if (cls == 0x04 && sub == 0x01) return "ac97";
        if (cls == 0x02 && ven == 0x8086) {
            if (did == 0x100E || did == 0x100F || did == 0x10D3) return "e1000";
            switch (did) {
                case 0x10C9: case 0x125C: case 0x125B: case 0x125D: case 0x125E:
                case 0x3102: case 0x5503: case 0x15F3: case 0x15F2: case 0x15F8:
                case 0x15F7: case 0x3100: case 0x3101: case 0x5502: case 0x0D9F:
                    return "igc";
                default: break;
            }
        }
        if (cls == 0x02) {   // wifi_dev.cpp is_wireless()
            bool wl = sub == 0x80;
            if (ven == 0x168C || ven == 0x17CB || ven == 0x14E4 || ven == 0x1814) wl = true;
            if (ven == 0x8086 && (did == 0x2723 || did == 0x2725 || did == 0x24FD || did == 0x24F3 ||
                                  did == 0x095A || did == 0x08B1 || did == 0x2526 || did == 0x9DF0 ||
                                  did == 0xA0F0)) wl = true;
            if (ven == 0x10EC && (did == 0x8821 || did == 0x8723 || did == 0xB822 || did == 0x8812)) wl = true;
            if (wl) {
                if (ven == 0x8086) return "wifi-iwl";
                if (ven == 0x168C || ven == 0x17CB) return "wifi-ath";
                if (ven == 0x14E4) return "wifi-brcm";
                if (ven == 0x10EC || ven == 0x1814) return "wifi-rtw";
                return "wifi";
            }
        }
        if (cls == 0x03) {
            if (ven == 0x8086) return "intel-gpu";
            if (ven == 0x10DE) return "nvidia-gpu";
            if (ven == 0x1002) return "amd-gpu";
            if (ven == 0x1AF4 && did == 0x1050) return "virtio-gpu";
            if (ven == 0x1234 && did == 0x1111) return "bga";
        }
        return nullptr;
    }

    // one claim token per pci function (vocabulary in docs/developers/hwreport.md).
    void claim_pci(Rep& r, const PciRow& d) {
        uint32_t bdf = ((uint32_t)d.bus << 16) | ((uint32_t)d.dev << 8) | d.fn;
        if (PCIPassthrough::IsReserved(d.bus, d.dev, d.fn)) { r.s("reserved:vm-passthrough"); return; }
        const char* run = KldAuto::RunningFamilyFor(bdf);
        if (run) { r.s("kld:"); r.s(run); return; }
        const char* nat = native_pci_name(d.ven, d.did, d.cc);
        if (nat) { r.s("native:"); r.s(nat); return; }
        const char* fam = nullptr; bool need = false;
        if (KldAuto::TablePresent() &&
            KldAuto::MatchDevice(d.ven, d.did, d.sven, d.sdid, d.cc, &fam, &need) && fam) {
            r.s(KldAuto::FamilyEmbedded(fam) ? "kld-candidate:" : "kld-unbuilt:");
            r.s(fam);
            return;
        }
        r.s("none");
    }

    int scan_pci_rows() {
        int n = 0;
        for (int bus = 0; bus < 256; bus++) {
            Scheduler::CondResched();   // 256 buses of port reads held the cpu 250-430 ms
            for (int dev = 0; dev < 32; dev++) {
                uint8_t hdr0 = (uint8_t)(cfg32((uint8_t)bus, (uint8_t)dev, 0, 0x0C) >> 16);
                int fns = (hdr0 & 0x80) ? 8 : 1;
                for (int fn = 0; fn < fns; fn++) {
                    uint32_t id = cfg32((uint8_t)bus, (uint8_t)dev, (uint8_t)fn, 0x00);
                    if ((id & 0xFFFF) == 0xFFFF || (id & 0xFFFF) == 0) { if (fn == 0) break; continue; }
                    if (n >= REP_MAX_PCI) return n;
                    PciRow& d = g_rep_pci[n++];
                    d.bus = (uint8_t)bus; d.dev = (uint8_t)dev; d.fn = (uint8_t)fn;
                    d.ven = (uint16_t)id; d.did = (uint16_t)(id >> 16);
                    d.cc = cfg32(d.bus, d.dev, d.fn, 0x08) >> 8;
                    d.hdr = (uint8_t)(cfg32(d.bus, d.dev, d.fn, 0x0C) >> 16) & 0x7F;
                    d.sven = d.sdid = 0;
                    if (d.hdr == 0) {
                        uint32_t ss = cfg32(d.bus, d.dev, d.fn, 0x2C);
                        d.sven = (uint16_t)ss; d.sdid = (uint16_t)(ss >> 16);
                    } else if (d.hdr == 1 && (cfg16(d.bus, d.dev, d.fn, 0x06) & 0x10)) {
                        // a bridge keeps its subsystem ids in the SSVID capability (0x0D),
                        // which is where lspci reads them too
                        uint8_t cp = (uint8_t)cfg32(d.bus, d.dev, d.fn, 0x34) & 0xFC;
                        for (int guard = 0; cp >= 0x40 && guard < 48; guard++) {
                            uint32_t h = cfg32(d.bus, d.dev, d.fn, cp);
                            if ((uint8_t)h == 0x0D) {
                                uint32_t ss = cfg32(d.bus, d.dev, d.fn, (uint8_t)(cp + 4));
                                d.sven = (uint16_t)ss; d.sdid = (uint16_t)(ss >> 16);
                                break;
                            }
                            cp = (uint8_t)(h >> 8) & 0xFC;
                        }
                    }
                }
            }
        }
        return n;
    }

    // acpi: tables are read through the identity map, bounded like the kld broker does it.
    struct SigCount { char sig[5]; int n; };
    constexpr int REP_MAX_SIG = 96;
    SigCount g_rep_sig[REP_MAX_SIG];
    int g_rep_nsig;
    int g_rep_unreadable;

    bool acpi_ok(uint64_t a, uint32_t len) {
        return a && a + len <= PMM::IDENTITY_CEIL_BYTES && a + len > a;
    }
    void sig_add(const uint8_t* s4) {
        for (int i = 0; i < 4; i++) if (s4[i] < 0x20 || s4[i] > 0x7E) return;
        for (int i = 0; i < g_rep_nsig; i++) {
            bool m = true;
            for (int k = 0; k < 4; k++) if ((uint8_t)g_rep_sig[i].sig[k] != s4[k]) { m = false; break; }
            if (m) { g_rep_sig[i].n++; return; }
        }
        if (g_rep_nsig >= REP_MAX_SIG) return;
        SigCount& e = g_rep_sig[g_rep_nsig++];
        for (int k = 0; k < 4; k++) e.sig[k] = (char)s4[k];
        e.sig[4] = 0; e.n = 1;
    }
    bool acpi_sig_is(uint64_t a, const char* want) {
        if (!acpi_ok(a, 36)) return false;
        const uint8_t* t = (const uint8_t*)(uintptr_t)a;
        return t[0] == (uint8_t)want[0] && t[1] == (uint8_t)want[1] && t[2] == (uint8_t)want[2] && t[3] == (uint8_t)want[3];
    }
    void acpi_collect(uint64_t* xsdt_out, uint64_t* rsdt_out) {
        g_rep_nsig = 0; g_rep_unreadable = 0;
        *xsdt_out = *rsdt_out = 0;
        uint64_t rsdp = BootAcpi::Rsdp();
        if (!rsdp) return;
        const uint8_t* r = (const uint8_t*)(uintptr_t)rsdp;
        *rsdt_out = *(const uint32_t*)(r + 16);
        if (r[15] >= 2) *xsdt_out = *(const uint64_t*)(r + 24);
        uint64_t root = 0; bool wide = false;
        if (*xsdt_out && acpi_sig_is(*xsdt_out, "XSDT")) { root = *xsdt_out; wide = true; }
        else if (*rsdt_out && acpi_sig_is(*rsdt_out, "RSDT")) root = *rsdt_out;
        if (!root) return;
        const uint8_t* h = (const uint8_t*)(uintptr_t)root;
        uint32_t len = *(const uint32_t*)(h + 4);
        if (len < 36 || len > (1u << 20) || !acpi_ok(root, len)) return;
        uint32_t esz = wide ? 8 : 4, n = (len - 36) / esz;
        for (uint32_t i = 0; i < n; i++) {
            uint64_t tp = wide ? *(const uint64_t*)(h + 36 + i * 8) : *(const uint32_t*)(h + 36 + i * 4);
            if (!acpi_ok(tp, 36)) { g_rep_unreadable++; continue; }
            const uint8_t* t = (const uint8_t*)(uintptr_t)tp;
            sig_add(t);
            if (t[0] == 'F' && t[1] == 'A' && t[2] == 'C' && t[3] == 'P') {
                uint32_t fl = *(const uint32_t*)(t + 4);
                if (fl < 44 || !acpi_ok(tp, fl)) continue;
                uint64_t dsdt = *(const uint32_t*)(t + 40);
                if (fl >= 148 && t[8] >= 3 && *(const uint64_t*)(t + 140)) dsdt = *(const uint64_t*)(t + 140);
                if (acpi_sig_is(dsdt, "DSDT")) sig_add((const uint8_t*)(uintptr_t)dsdt); else g_rep_unreadable++;
                uint64_t facs = *(const uint32_t*)(t + 36);
                if (fl >= 140 && *(const uint64_t*)(t + 132)) facs = *(const uint64_t*)(t + 132);
                if (facs && acpi_sig_is(facs, "FACS")) sig_add((const uint8_t*)(uintptr_t)facs);
            }
        }
        // a table's name is its first four letters (linux numbers repeats: SSDT, SSDT1 ...), so
        // the list is one line per signature with a count. sorted like `LC_ALL=C sort`.
        for (int i = 1; i < g_rep_nsig; i++)
            for (int j = i; j > 0 && rstr_cmp(g_rep_sig[j - 1].sig, g_rep_sig[j].sig) > 0; j--) {
                SigCount t = g_rep_sig[j]; g_rep_sig[j] = g_rep_sig[j - 1]; g_rep_sig[j - 1] = t;
            }
    }

    // usb: one line per attached device (root hubs excluded), sorted as text.
    constexpr int REP_MAX_USB = 64;
    constexpr int REP_USB_LINE = 112;
    char g_rep_usb[REP_MAX_USB][REP_USB_LINE];
}

int HwInfo::Report(char* buf, int cap) {
    uint32_t e = 0;
    if (!__atomic_compare_exchange_n(&g_rep_busy, &e, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return 0;
    Rep r{buf, 0, cap};
    buf[0] = 0;

    // cpu brand, one space between words
    uint32_t cp[12];
    for (uint32_t i = 0; i < 3; i++) {
        uint32_t a, b, c, d;
        __asm__ __volatile__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000002u + i), "c"(0));
        cp[i * 4] = a; cp[i * 4 + 1] = b; cp[i * 4 + 2] = c; cp[i * 4 + 3] = d;
    }
    char brand[49]; int bn = 0; bool sp = true;
    for (int i = 0; i < 48; i++) {
        char ch = ((const char*)cp)[i];
        if (!ch) break;
        if (ch == ' ' || ch == '"') { if (!sp) { brand[bn++] = ' '; sp = true; } continue; }
        brand[bn++] = ch; sp = false;
    }
    while (bn && brand[bn - 1] == ' ') bn--;
    brand[bn] = 0;

    int npci = scan_pci_rows();
    uint64_t ram_gb = (PMM::GetTotalMemory() + (1ULL << 30) - 1) >> 30;

    r.s("# kurono-hwreport format 1\n");
    r.s("# tool: kos hwreport (kurono). tools/hwreport/linux-hwreport.sh prints the same lines on Linux.\n");
    r.s("# diff two reports with: diff <(grep -v '^#' A) <(grep -v '^#' B)   (only the claim= column and acpi addresses should differ)\n");
    r.s("# boot: "); r.s(BootAcpi::IsEfiBoot() ? "efi" : "bios"); r.s("\n");
    if (DiskLog::LiveUsb()) r.s("# live: usb stick, hardware report and KURONO.LOG are on the stick\n");
    const char* cl = Kos::Cmdline();
    bool kauto = false;
    if (cl) for (const char* q = cl; *q && !kauto; q++) {
        const char* k = "kurono.kld=auto"; int i = 0;
        while (k[i] && q[i] == k[i]) i++;
        kauto = !k[i] && (q == cl || q[-1] == ' ') && (q[i] == 0 || q[i] == ' ');
    }
    r.s("# kld: match table "); r.s(KldAuto::TablePresent() ? "present" : "absent");
    r.s(", auto-match "); r.s(kauto ? "on (kurono.kld=auto)" : "off (boot with kurono.kld=auto to start containers)"); r.s("\n");

    r.s("summary cpu=\""); r.s(brand); r.s("\" cpus_online="); r.dec(SMP::OnlineCount());
    r.s(" ram_gb="); r.dec(ram_gb); r.s(" gpu=");
    int ng = 0;
    for (int i = 0; i < npci; i++) {
        if ((g_rep_pci[i].cc >> 16) != 0x03) continue;
        if (ng++) r.c(',');
        r.hex(g_rep_pci[i].ven, 4); r.c(':'); r.hex(g_rep_pci[i].did, 4);
    }
    if (!ng) r.s("none");
    r.c('\n');

    // pci: bdf vendor:device sub=ssvid:ssdid class=bbss claim=...
    for (int i = 0; i < npci; i++) {
        const PciRow& d = g_rep_pci[i];
        r.s("pci "); r.hex(d.bus, 2); r.c(':'); r.hex(d.dev, 2); r.c('.'); r.hex(d.fn, 1);
        r.c(' '); r.hex(d.ven, 4); r.c(':'); r.hex(d.did, 4);
        r.s(" sub=");
        if (d.sven != 0 && d.sven != 0xFFFF) { r.hex(d.sven, 4); r.c(':'); r.hex(d.sdid, 4); }
        else r.s("----:----");
        r.s(" class="); r.hex(d.cc >> 8, 4);
        r.s(" claim="); claim_pci(r, d); r.c('\n');
    }
    Scheduler::CondResched();

    // usb: ids, device class, and what holds the device's interfaces
    int nusb = 0;
    int nctl = USB::ControllerCount();
    for (int c = 0; c < nctl; c++) {
        for (int i = 0; i < USB_MAX_DEVICES && nusb < REP_MAX_USB; i++) {
            int gid = c * USB_MAX_DEVICES + i;
            if (!USB::GidValid(gid)) continue;
            const USBDeviceInfo* di = USB::GidInfo(gid);
            const USBDeviceRuntime* rt = USB::GidRuntime(gid);
            if (!di || !rt || !di->connected) continue;
            char line[REP_USB_LINE];
            Rep u{line, 0, (int)sizeof(line)};
            u.s("usb "); u.hex(di->vendor_id, 4); u.c(':'); u.hex(di->product_id, 4);
            u.s(" class="); u.hex(di->dev_class, 2); u.s(" claim=");
            int k = 0;
            auto add = [&](const char* nm) { u.s(k++ ? ",native:" : "native:"); u.s(nm); };
            if (rt->is_hub || rt->hid_type == USB_HID_HUB) add("hub");
            if (rt->hid_type == USB_HID_KEYBOARD) add("hid-keyboard");
            if (rt->hid_type == USB_HID_MOUSE) add("hid-mouse");
            if (rt->is_msd) add("usb-storage");
            if (rt->has_audio) add("usb-audio");
            if (!k) u.s("none");
            int p = 0; while (line[p] && p < REP_USB_LINE - 1) { g_rep_usb[nusb][p] = line[p]; p++; }
            g_rep_usb[nusb][p] = 0;
            nusb++;
        }
    }
    for (int i = 1; i < nusb; i++)
        for (int j = i; j > 0 && rstr_cmp(g_rep_usb[j - 1], g_rep_usb[j]) > 0; j--) {
            char t[REP_USB_LINE];
            for (int k = 0; k < REP_USB_LINE; k++) { t[k] = g_rep_usb[j][k]; g_rep_usb[j][k] = g_rep_usb[j - 1][k]; g_rep_usb[j - 1][k] = t[k]; }
        }
    for (int i = 0; i < nusb; i++) { r.s(g_rep_usb[i]); r.c('\n'); }

    // acpi
    uint64_t xsdt = 0, rsdt = 0;
    acpi_collect(&xsdt, &rsdt);
    uint64_t fw = BootAcpi::FwRsdp();
    r.s("acpi.rsdp "); if (fw) { r.s("0x"); r.hex(fw, 16); } else r.s("unknown");
    r.s("\nacpi.xsdt "); if (xsdt) { r.s("0x"); r.hex(xsdt, 16); } else r.s("none");
    r.s("\nacpi.rsdt "); if (rsdt) { r.s("0x"); r.hex(rsdt, 16); } else r.s("none");
    r.c('\n');
    bool dmar = false, ivrs = false;
    for (int i = 0; i < g_rep_nsig; i++) {
        r.s("acpi.table "); r.s(g_rep_sig[i].sig); r.s(" x"); r.dec((uint64_t)g_rep_sig[i].n); r.c('\n');
        if (rstr_cmp(g_rep_sig[i].sig, "DMAR") == 0) dmar = true;
        if (rstr_cmp(g_rep_sig[i].sig, "IVRS") == 0) ivrs = true;
    }
    // the loader saw one even if the walk could not read it
    if (const uint8_t* h = (const uint8_t*)(uintptr_t)BootAcpi::DmarHint()) (h[0] == 'I' ? ivrs : dmar) = true;
    if (g_rep_unreadable) { r.s("# acpi: "); r.dec((uint64_t)g_rep_unreadable); r.s(" table pointer(s) unreadable\n"); }
    r.s("acpi.dmar "); r.s(dmar ? "present" : "absent"); r.c('\n');
    r.s("acpi.ivrs "); r.s(ivrs ? "present" : "absent"); r.c('\n');
    char im[160];
    KldIommu::AppendReport(im, sizeof(im));
    r.s(im);
    r.s("# end of report\n");
    __atomic_store_n(&g_rep_busy, 0u, __ATOMIC_RELEASE);
    return r.p;
}

void HwInfo::DumpAll() {
    SerialLogger::Log("[hw] hardware inventory\r\n");
    // the inventory is a long uart busy-wait, so it has voluntary preemption points
    // between sections to release the bsp.
    dump_cpu();
    Scheduler::CondResched();
    dump_pci();
    Scheduler::CondResched();
    dump_ps2();
    Scheduler::CondResched();

    static char buf[8192];
    buf[0] = 0; USB::DumpInfo(buf, sizeof(buf));            log_block("[hw] usb: ", buf);
    USB::LogAllPorts();                                      // [usbports] every controller + port
    SerialLogger::Log(USB::IsHIDInputEnabled() ? "[hw] usb hid input forwarding: ON\r\n"
                                               : "[hw] usb hid input forwarding: OFF (usb kbd/mouse ignored)\r\n");
    buf[0] = 0; DisplayManager::DumpInfo(buf, sizeof(buf)); log_block("[hw] display: ", buf);
    DumpIntelDisplay();   // read-only intel display engine state
    Scheduler::CondResched();
    for (int i = 0; i < BlockDev::Count(); i++) {
        buf[0] = 0; BlockDev::Describe(i, buf, 512);        log_block("[hw] disk: ", buf);
    }
    buf[0] = 0; PersistStore::Describe(buf, 256);           log_block("[hw] persist: ", buf);
    buf[0] = 0; TCPStack::DumpInfo(buf, sizeof(buf));       log_block("[hw] net: ", buf);
    SerialLogger::Log("[hw] end of inventory\r\n");
    // the second inventory of a boot (disklog tick 20, after the kld runner has
    // had its turn) also logs the `kos hwreport` text, so a KURONO.LOG from a
    // machine that never reached a shell still carries the ids.
    static int s_calls;
    if (++s_calls == 2) {
        static char rep[32768];
        int n = HwInfo::Report(rep, sizeof(rep));
        if (n > 0) {
            SerialLogger::Log("[hwreport] ---- begin ----\r\n");
            char* line = rep; int k = 0;
            for (char* q = rep; *q; q++) {
                if (*q != '\n') continue;
                *q = 0;
                SerialLogger::Log("[hwreport] "); SerialLogger::Log(line); SerialLogger::Log("\r\n");
                line = q + 1;
                if (++k % 24 == 0) Scheduler::CondResched();
            }
            SerialLogger::Log("[hwreport] ---- end ----\r\n");
        }
    }
}

extern volatile uint32_t g_kbdiag_init[4];   // keyboard.cpp

void HwInfo::KbDiag(int sample) {
    uint8_t st;
    __asm__ __volatile__("inb $0x64, %0" : "=a"(st));
    SerialLogger::Log("[kbdiag] sample "); log_u((uint64_t)sample);
    SerialLogger::Log(" up "); log_u(Scheduler::NowMs() / 1000);
    SerialLogger::Log("s | i8042 status 0x"); log_hex(st, 2);
    SerialLogger::Log(st == 0xFF ? " (no controller)" : " (controller present)");
    SerialLogger::Log(" | init: command byte ");
    if (g_kbdiag_init[0]) { SerialLogger::Log("0x"); log_hex(g_kbdiag_init[1], 2); } else SerialLogger::Log("unreadable");
    SerialLogger::Log(" kbd enable-reply ");
    if (g_kbdiag_init[2]) { SerialLogger::Log("0x"); log_hex(g_kbdiag_init[3], 2); SerialLogger::Log(g_kbdiag_init[3] == 0xFA ? " (ack: ps/2 keyboard answered)" : " (not an ack)"); }
    else SerialLogger::Log("none (no ps/2 keyboard answered)");
    SerialLogger::Log(" | ps2 scancodes "); log_u(g_kbd_ps2);
    SerialLogger::Log(" usb kbd reports "); log_u(g_kbd_usb);
    SerialLogger::Log(" usb hid input ");
    SerialLogger::Log(USB::IsHIDInputEnabled() ? "ON" : "OFF");
    SerialLogger::Log("\r\n");
    USB::LogKbDiag();
}

extern volatile uint32_t g_kbdbg[8];
extern volatile uint32_t g_imdbg[4];
extern volatile uint32_t g_termdbg[4];
namespace Kpty { extern volatile uint32_t g_ptydbg[8]; }

void HwInfo::Heartbeat() {
    // key path: scancodes -> chars -> terminal; any drop shows here
    SerialLogger::Log("[kbpath] ps2 "); log_u(g_kbd_ps2);
    SerialLogger::Log(" usb "); log_u(g_kbd_usb);
    SerialLogger::Log(" enq "); log_u(g_kbdbg[3]);
    SerialLogger::Log(" enqdrop "); log_u(g_kbdbg[0]);
    SerialLogger::Log(" irq1 "); log_u(g_kbdbg[5]);
    SerialLogger::Log(" imq "); log_u(g_imdbg[1]);
    SerialLogger::Log(" imdrop "); log_u(g_imdbg[0]);
    SerialLogger::Log(" maxgap "); log_u(g_kbdbg[1]);
    SerialLogger::Log("ms maxdrain "); log_u(g_kbdbg[2]);
    SerialLogger::Log(" term in "); log_u(g_termdbg[0]);
    SerialLogger::Log(" typed "); log_u(g_termdbg[1]);
    SerialLogger::Log(" pty in "); log_u(Kpty::g_ptydbg[0]);
    SerialLogger::Log(" rd "); log_u(Kpty::g_ptydbg[1]);
    SerialLogger::Log(" got "); log_u(Kpty::g_ptydbg[2]);
    SerialLogger::Log(" eagain "); log_u(Kpty::g_ptydbg[3]);
    SerialLogger::Log(" wr "); log_u(Kpty::g_ptydbg[4]);
    SerialLogger::Log(" wbytes "); log_u(Kpty::g_ptydbg[5]);
    SerialLogger::Log(" wblock "); log_u(Kpty::g_ptydbg[6]);
    SerialLogger::Log(" peak "); log_u(Kpty::g_ptydbg[7]);
    SerialLogger::Log(" ahead "); log_u(g_termdbg[2]);
    SerialLogger::Log(" enterlost "); log_u(g_termdbg[3]);
    SerialLogger::Log("\r\n");
    g_kbdbg[1] = 0;
    SerialLogger::Log("[hb] up ");
    log_u(Scheduler::NowMs() / 1000);
    // free physical memory in the heartbeat: read-only pmm query, to spot leaks over a session
    SerialLogger::Log("s | free mb "); log_u((uint32_t)(PMM::GetFreeMemory() / (1024 * 1024)));
    SerialLogger::Log("s | ps2 keys "); log_u(g_kbd_ps2);
    SerialLogger::Log(" usb kbd "); log_u(g_kbd_usb);
    SerialLogger::Log(" | mouse events "); log_u(g_mouse_ev);
    SerialLogger::Log(" usb mouse "); log_u(g_mouse_usb);
    // input polls: if this stops growing the desktop loop is stuck (frozen),
    // if it grows while the counters stay 0 the devices are not delivering.
    // i8042 status: bit 0 set = a byte is waiting that nobody has read.
    SerialLogger::Log(" | input polls "); log_u(g_polls);
    uint8_t st;
    __asm__ __volatile__("inb $0x64, %0" : "=a"(st));
    SerialLogger::Log(" | i8042 status 0x"); log_hex(st, 2);
    SerialLogger::Log("\r\n");
}

// end of file.
