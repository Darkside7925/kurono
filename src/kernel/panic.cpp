#include "../hotswap/hotswap.h"
#include "../hyper/load.h"
#include "../drivers/cpu_detect.h"   // tsc rate for the countdown
#include "kscreen.h"   // recovery R9 red screen
#include "panic.h"
#include "pmm.h"
#include "multiboot.h"
#include "../hal/hal.h"
#include "../drivers/serial.h"
#include "../drivers/rtc.h"
#include "../fs/kvfs.h"
#include "../proc/kernel_locks.h"   // g_vfs_lock - panic-path deadlock guard
#include "../drivers/disklog.h"    // save the log to KURONO.LOG before the reboot
#include "../proc/smp.h"           // the panicking cpu for the nmi park
#include "kcrash.h"                // KPANIC.LOG crash record for `kos crash`
#include "../system/warmswitch.h"  // warm switch: panic returns to linux
#include "vmm.h"
#include "../proc/scheduler.h"
#include "../drivers/timer.h"
#include "../system/bootcfg.h"      // panic -> reboot -> a second early panic -> Recovery
#include "../linux/linux_syscall.h"  // KlsHeldHere for the "Held:" field
#include "../proc/lockcheck.h"     // g_lockcheck_on
extern "C" uint8_t kernel_text_start;   // boot/kurono_linker.ld
extern "C" uint8_t kernel_text_end;
// proc/lockcheck.cpp: the locks a cpu holds by lockcheck's side table
int LockCheckPanicHeld(uint32_t cpu, char* out, int cap);
#include "../../logo.h"

namespace MiniDump {
    uint64_t PhysAddr() { return PMM::MinidumpSlot(); }
}

namespace {
    volatile bool g_panicking = false;
    volatile uint32_t g_panic_cpu = 0xFFFFFFFFu;   // who set g_panicking
    // the first cpu that gets here owns the crash, all others stop. a second one that failed in the same moment
    // wrote its registers over the first one's, or both stopped each other and nobody restarted
    volatile uint32_t g_owner = 0;                 // cpu index + 1
    bool own_panic() {
        const uint32_t me = SMP::CpuIndex() + 1u;
        uint32_t e = 0;
        return __atomic_compare_exchange_n(&g_owner, &e, me, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) || e == me;
    }

    struct PanicFramebuffer {
        uint64_t addr;
        uint32_t pitch;
        uint32_t width;
        uint32_t height;
        uint8_t bpp;
        bool valid;
    };

    struct PanicDump {
        uint32_t stop_code;
        uint32_t vector;
        uint64_t rip;
        uint64_t cs;
        uint64_t rsp;
        uint64_t ss;
        uint64_t rflags;
        uint64_t cr2;
        uint64_t error_code;
        uint64_t rax;
        uint64_t rbx;
        uint64_t rcx;
        uint64_t rdx;
        uint64_t rsi;
        uint64_t rdi;
        uint64_t rbp;
        // r8-r15 captured from the interrupt frame so the minidump records the
        // true fault-context extended registers (not the dump path's live
        // values); zero for direct kebugcheckex calls.
        uint64_t r8;
        uint64_t r9;
        uint64_t r10;
        uint64_t r11;
        uint64_t r12;
        uint64_t r13;
        uint64_t r14;
        uint64_t r15;
        bool     have_extended;   // 1 when r8-r15 above came from a frame
        uint64_t param1;
        uint64_t param2;
        uint64_t param3;
        uint64_t param4;
        const char* reason;
        const char* file;
        uint32_t line;
    };

    PanicFramebuffer g_fb = {};
    PanicDump g_dump = {};
    bool g_classic = false;                       // kurono.panic.classic=1
    uint32_t g_recovered_stop = 0xFFFFFFFFu;     // LastRecoveredStopCode

    // one real second for the countdown: the tsc rate the boot calibrated,
    // else the old pause loop.
    static void panic_wait_1s() {
        uint64_t f = CPUDetect::GetInfo().frequency.tsc_frequency;
        if (f < 1000000ull || f > 20000000000ull) {
            for (volatile uint32_t i = 0; i < 32000000u; i++) asm volatile("pause");
            return;
        }
        uint32_t lo, hi;
        __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
        uint64_t t0 = ((uint64_t)hi << 32) | lo;
        for (;;) {
            Hyper::Beat();      // still at work, not hung
            __asm__ __volatile__("pause; rdtsc" : "=a"(lo), "=d"(hi));
            if ((((uint64_t)hi << 32) | lo) - t0 >= f) return;
        }
    }

    static inline void outb(uint16_t port, uint8_t value) {
        asm volatile("outb %0, %1" : : "a"(value), "Nd"(port));
    }

    static inline uint64_t rdmsr(uint32_t msr) {
        uint32_t lo, hi;
        asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
        return ((uint64_t)hi << 32) | lo;
    }

    static inline void mmio_write32(uint64_t addr, uint32_t value) {
        *((volatile uint32_t*)(uintptr_t)addr) = value;
    }

    static void busy_delay(uint32_t loops) {
        for (volatile uint32_t i = 0; i < loops; i++) {
            asm volatile("pause");
        }
    }

    static void try_halt_other_cpus() {
        const uint64_t apic_base = rdmsr(0x1B);
        if ((apic_base & (1ULL << 11)) == 0) {
            return;
        }
        const uint64_t lapic = apic_base & 0xFFFFF000ULL;
        const uint64_t icr_low = lapic + 0x300;
        const uint32_t delivery_mode_nmi = (4u << 8);
        const uint32_t level_assert = (1u << 14);
        const uint32_t trigger_edge = 0u;
        const uint32_t shorthand_all_but_self = (3u << 18);
        if (apic_base & (1ULL << 10)) {
            // x2apic (locked on): the mmio window is dead, the icr is msr 0x830
            uint64_t v = delivery_mode_nmi | level_assert | trigger_edge | shorthand_all_but_self;
            asm volatile("wrmsr" : : "a"((uint32_t)v), "d"((uint32_t)(v >> 32)), "c"(0x830u));
            return;
        }
        mmio_write32(icr_low, delivery_mode_nmi | level_assert | trigger_edge | shorthand_all_but_self);
    }

    static inline uint32_t compose_color(uint8_t r, uint8_t g, uint8_t b) {
        return (0xFFu << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
    }

    // write a single pixel using a volatile pointer.
    // for individual pixels (text glyphs), this is fine.
    static void put_pixel(uint32_t x, uint32_t y, uint32_t color) {
        if (!g_fb.valid || x >= g_fb.width || y >= g_fb.height) return;
        volatile uint8_t* p = (volatile uint8_t*)(uintptr_t)
            (g_fb.addr + (uint64_t)y * g_fb.pitch + (uint64_t)x * (g_fb.bpp / 8));
        uint8_t b = (uint8_t)(color & 0xFF);
        uint8_t g = (uint8_t)((color >> 8) & 0xFF);
        uint8_t r = (uint8_t)((color >> 16) & 0xFF);
        if (g_fb.bpp == 32) {
            // use movnti (non-temporal 32-bit store) - works on wb, wc, and uc memory.
            uint32_t bgra = ((uint32_t)0xFF << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
            __asm__ __volatile__("movnti %1, (%0)" :: "r"((void*)p), "r"(bgra) : "memory");
        } else if (g_fb.bpp == 24) {
            p[0] = b; p[1] = g; p[2] = r;
        } else if (g_fb.bpp == 16) {
            uint16_t px = ((uint16_t)(r >> 3) << 11) | ((uint16_t)(g >> 2) << 5) | (uint16_t)(b >> 3);
            *((volatile uint16_t*)p) = px;
        }
    }

    // fill rectangle using nt stores (row at a time) + sfence per row.
    // this ensures writes bypass cache and reach the display on wc memory.
    static void fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color) {
        if (!g_fb.valid) return;
        uint8_t b = (uint8_t)(color & 0xFF);
        uint8_t g_c = (uint8_t)((color >> 8) & 0xFF);
        uint8_t r = (uint8_t)((color >> 16) & 0xFF);
        uint32_t bgra = ((uint32_t)0xFF << 24) | ((uint32_t)r << 16) | ((uint32_t)g_c << 8) | b;

        for (uint32_t yy = 0; yy < h; yy++) {
            uint32_t py = y + yy;
            if (py >= g_fb.height) break;
            volatile uint8_t* row = (volatile uint8_t*)(uintptr_t)
                (g_fb.addr + (uint64_t)py * g_fb.pitch + (uint64_t)x * (g_fb.bpp / 8));

            if (g_fb.bpp == 32) {
                volatile uint32_t* row32 = (volatile uint32_t*)row;
                for (uint32_t xx = 0; xx < w && (x + xx) < g_fb.width; xx++) {
                    __asm__ __volatile__("movnti %1, (%0)" :: "r"((void*)&row32[xx]), "r"(bgra) : "memory");
                }
            } else if (g_fb.bpp == 24) {
                for (uint32_t xx = 0; xx < w && (x + xx) < g_fb.width; xx++) {
                    volatile uint8_t* p = row + xx * 3;
                    p[0] = b; p[1] = g_c; p[2] = r;
                }
            } else if (g_fb.bpp == 16) {
                uint16_t px16 = ((uint16_t)(r >> 3) << 11) | ((uint16_t)(g_c >> 2) << 5) | (uint16_t)(b >> 3);
                volatile uint16_t* row16 = (volatile uint16_t*)row;
                for (uint32_t xx = 0; xx < w && (x + xx) < g_fb.width; xx++) {
                    row16[xx] = px16;
                }
            }
            // sfence after each row - drains wc buffer so display sees the writes
            __asm__ __volatile__("sfence" ::: "memory");
        }
    }

    static const uint8_t GLYPH_SPACE[7] = {0,0,0,0,0,0,0};
    static const uint8_t GLYPH_DASH[7]  = {0,0,0,0x1F,0,0,0};
    static const uint8_t GLYPH_DOT[7]   = {0,0,0,0,0,0x0C,0x0C};
    static const uint8_t GLYPH_COLON[7] = {0,0x0C,0x0C,0,0x0C,0x0C,0};
    static const uint8_t GLYPH_SLASH[7] = {0x01,0x02,0x04,0x08,0x10,0,0};
    static const uint8_t GLYPH_HASH[7]  = {0x0A,0x1F,0x0A,0x0A,0x1F,0x0A,0};
    static const uint8_t GLYPH_LP[7]    = {0x06,0x08,0x10,0x10,0x10,0x08,0x06};
    static const uint8_t GLYPH_RP[7]    = {0x0C,0x02,0x01,0x01,0x01,0x02,0x0C};
    static const uint8_t GLYPH_EQ[7]    = {0,0x1F,0,0x1F,0,0,0};
    static const uint8_t GLYPH_Q[7]     = {0x0E,0x11,0x01,0x02,0x04,0,0x04};

    static const uint8_t GLYPH_0[7] = {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E};
    static const uint8_t GLYPH_1[7] = {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E};
    static const uint8_t GLYPH_2[7] = {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F};
    static const uint8_t GLYPH_3[7] = {0x1F,0x01,0x02,0x06,0x01,0x11,0x0E};
    static const uint8_t GLYPH_4[7] = {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02};
    static const uint8_t GLYPH_5[7] = {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E};
    static const uint8_t GLYPH_6[7] = {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E};
    static const uint8_t GLYPH_7[7] = {0x1F,0x01,0x02,0x04,0x08,0x08,0x08};
    static const uint8_t GLYPH_8[7] = {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E};
    static const uint8_t GLYPH_9[7] = {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C};

    static const uint8_t GLYPH_A[7] = {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11};
    static const uint8_t GLYPH_B[7] = {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E};
    static const uint8_t GLYPH_C[7] = {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E};
    static const uint8_t GLYPH_D[7] = {0x1E,0x11,0x11,0x11,0x11,0x11,0x1E};
    static const uint8_t GLYPH_E[7] = {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F};
    static const uint8_t GLYPH_F[7] = {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10};
    static const uint8_t GLYPH_G[7] = {0x0E,0x11,0x10,0x13,0x11,0x11,0x0E};
    static const uint8_t GLYPH_H[7] = {0x11,0x11,0x11,0x1F,0x11,0x11,0x11};
    static const uint8_t GLYPH_I[7] = {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E};
    static const uint8_t GLYPH_J[7] = {0x01,0x01,0x01,0x01,0x01,0x11,0x0E};
    static const uint8_t GLYPH_K[7] = {0x11,0x12,0x14,0x18,0x14,0x12,0x11};
    static const uint8_t GLYPH_L[7] = {0x10,0x10,0x10,0x10,0x10,0x10,0x1F};
    static const uint8_t GLYPH_M[7] = {0x11,0x1B,0x15,0x15,0x11,0x11,0x11};
    static const uint8_t GLYPH_N[7] = {0x11,0x19,0x15,0x13,0x11,0x11,0x11};
    static const uint8_t GLYPH_O[7] = {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E};
    static const uint8_t GLYPH_P[7] = {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10};
    static const uint8_t GLYPH_R[7] = {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11};
    static const uint8_t GLYPH_S[7] = {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E};
    static const uint8_t GLYPH_T[7] = {0x1F,0x04,0x04,0x04,0x04,0x04,0x04};
    static const uint8_t GLYPH_U[7] = {0x11,0x11,0x11,0x11,0x11,0x11,0x0E};
    static const uint8_t GLYPH_V[7] = {0x11,0x11,0x11,0x11,0x0A,0x0A,0x04};
    static const uint8_t GLYPH_W[7] = {0x11,0x11,0x11,0x15,0x15,0x1B,0x11};
    static const uint8_t GLYPH_X[7] = {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11};
    static const uint8_t GLYPH_Y[7] = {0x11,0x11,0x0A,0x04,0x04,0x04,0x04};
    static const uint8_t GLYPH_Z[7] = {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F};

    static const uint8_t* glyph_for(char c) {
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        switch (c) {
            case ' ': return GLYPH_SPACE;
            case '-': return GLYPH_DASH;
            case '.': return GLYPH_DOT;
            case ':': return GLYPH_COLON;
            case '/': return GLYPH_SLASH;
            case '#': return GLYPH_HASH;
            case '(': return GLYPH_LP;
            case ')': return GLYPH_RP;
            case '=': return GLYPH_EQ;
            case '?': return GLYPH_Q;
            case '0': return GLYPH_0;
            case '1': return GLYPH_1;
            case '2': return GLYPH_2;
            case '3': return GLYPH_3;
            case '4': return GLYPH_4;
            case '5': return GLYPH_5;
            case '6': return GLYPH_6;
            case '7': return GLYPH_7;
            case '8': return GLYPH_8;
            case '9': return GLYPH_9;
            case 'A': return GLYPH_A;
            case 'B': return GLYPH_B;
            case 'C': return GLYPH_C;
            case 'D': return GLYPH_D;
            case 'E': return GLYPH_E;
            case 'F': return GLYPH_F;
            case 'G': return GLYPH_G;
            case 'H': return GLYPH_H;
            case 'I': return GLYPH_I;
            case 'J': return GLYPH_J;
            case 'K': return GLYPH_K;
            case 'L': return GLYPH_L;
            case 'M': return GLYPH_M;
            case 'N': return GLYPH_N;
            case 'O': return GLYPH_O;
            case 'P': return GLYPH_P;
            case 'R': return GLYPH_R;
            case 'S': return GLYPH_S;
            case 'T': return GLYPH_T;
            case 'U': return GLYPH_U;
            case 'V': return GLYPH_V;
            case 'W': return GLYPH_W;
            case 'X': return GLYPH_X;
            case 'Y': return GLYPH_Y;
            case 'Z': return GLYPH_Z;
            default: return GLYPH_Q;
        }
    }

    static void draw_char(uint32_t x, uint32_t y, char c, uint32_t color, uint32_t scale) {
        const uint8_t* glyph = glyph_for(c);
        for (uint32_t row = 0; row < 7; row++) {
            for (uint32_t col = 0; col < 5; col++) {
                if (glyph[row] & (1u << (4 - col))) {
                    fill_rect(x + col * scale, y + row * scale, scale, scale, color);
                }
            }
        }
    }

    static void draw_text(uint32_t x, uint32_t y, const char* text, uint32_t color, uint32_t scale) {
        if (!text) return;
        uint32_t cursor = x;
        for (size_t i = 0; text[i]; i++) {
            draw_char(cursor, y, text[i], color, scale);
            cursor += (6 * scale);
        }
    }

    static void to_hex16(uint64_t value, char out[17]) {
        const char* hex = "0123456789ABCDEF";
        for (int i = 15; i >= 0; i--) {
            out[i] = hex[value & 0xF];
            value >>= 4;
        }
        out[16] = 0;
    }

    static void to_hex8(uint32_t value, char out[9]) {
        const char* hex = "0123456789ABCDEF";
        for (int i = 7; i >= 0; i--) {
            out[i] = hex[value & 0xF];
            value >>= 4;
        }
        out[8] = 0;
    }

    static void to_dec(uint32_t value, char out[12]) {
        if (value == 0) {
            out[0] = '0'; out[1] = 0; return;
        }
        char temp[12];
        int idx = 0;
        while (value && idx < 11) {
            temp[idx++] = (char)('0' + (value % 10));
            value /= 10;
        }
        int outi = 0;
        while (idx > 0) out[outi++] = temp[--idx];
        out[outi] = 0;
    }

    static void render_panic_status(uint32_t countdown_secs) {
        if (!g_fb.valid) return;

        const uint32_t text_color = compose_color(170, 170, 170);
        const uint32_t accent_color = compose_color(120, 170, 255);
        const uint32_t ok_color = compose_color(120, 220, 120);
        const uint32_t bg_color = compose_color(0, 0, 0);

        uint32_t x = 112;
        uint32_t y = (g_fb.height > 600) ? (g_fb.height - 120) : (g_fb.height - 90);
        uint32_t w = g_fb.width > 260 ? (g_fb.width - 224) : (g_fb.width - 20);
        if ((int32_t)w < 120) w = 120;

        fill_rect(x - 12, y - 20, w + 24, 92, bg_color);
        draw_text(x, y - 18, "SYSTEM PANIC RECOVERY", accent_color, 2);

        char secs[12];
        to_dec(countdown_secs, secs);

        draw_text(x, y + 18, "REBOOTING IN", text_color, 2);
        draw_text(x + 156, y + 18, secs, ok_color, 2);
        draw_text(x + 180, y + 18, "SECONDS", text_color, 2);
        __asm__ __volatile__("wbinvd" ::: "memory");
    }

    static void render_evacuation_screen() {
        if (!g_fb.valid) return;

        const uint32_t bg_color = compose_color(0, 56, 132);
        const uint32_t title_color = compose_color(255, 255, 255);
        const uint32_t text_color = compose_color(220, 235, 255);
        const uint32_t accent_color = compose_color(255, 235, 140);

        fill_rect(0, 0, g_fb.width, g_fb.height, bg_color);

        uint32_t left = (g_fb.width > 960) ? 84 : 28;
        uint32_t top  = (g_fb.height > 720) ? 72 : 32;

        draw_text(left, top, "KURONO BSOD", title_color, 4);
        draw_text(left, top + 52, "KERNEL PANIC EVACUATION", accent_color, 2);
        draw_text(left, top + 86, "THE KERNEL CRASHED - EMERGENCY RECOVERY ACTIVE", text_color, 2);

        char stop_hex[9];
        to_hex8(g_dump.stop_code, stop_hex);
        draw_text(left, top + 124, "STOP CODE:", title_color, 2);
        draw_text(left + 118, top + 124, stop_hex, text_color, 2);

        draw_text(left, top + 158, "LOADING CRASH SCREEN AND FORCING REBOOT", text_color, 2);
        draw_text(left, top + 190, "IF REBOOT STALLS, HOLD POWER BUTTON", text_color, 2);

        __asm__ __volatile__("sfence; mfence; wbinvd" ::: "memory");
    }

    // log a full 64-bit value as 16 hex digits (seriallogger only has 32-bit loghex)
    static void serial_log_hex64(uint64_t val) {
        SerialLogger::LogHex((uint32_t)(val >> 32));
        SerialLogger::LogHex((uint32_t)(val & 0xFFFFFFFF));
    }

    static void serial_dump() {
        SerialLogger::Log("\r\n=== KURONO KERNEL PANIC ===\r\n");
        SerialLogger::Log("StopCode: 0x");
        SerialLogger::LogHex(g_dump.stop_code);
        SerialLogger::Log(" Vector: ");
        SerialLogger::LogDec((int)g_dump.vector);
        SerialLogger::Log("\r\nRIP=0x");
        serial_log_hex64(g_dump.rip);
        SerialLogger::Log(" RSP=0x");
        serial_log_hex64(g_dump.rsp);
        SerialLogger::Log("\r\nRFLAGS=0x");
        serial_log_hex64(g_dump.rflags);
        SerialLogger::Log(" CS=0x");
        serial_log_hex64(g_dump.cs);
        SerialLogger::Log(" SS=0x");
        serial_log_hex64(g_dump.ss);
        SerialLogger::Log(" CR2=0x");
        serial_log_hex64(g_dump.cr2);
        SerialLogger::Log(" ERR=0x");
        serial_log_hex64(g_dump.error_code);
        SerialLogger::Log("\r\nRAX=0x");
        serial_log_hex64(g_dump.rax);
        SerialLogger::Log(" RBX=0x");
        serial_log_hex64(g_dump.rbx);
        SerialLogger::Log(" RCX=0x");
        serial_log_hex64(g_dump.rcx);
        SerialLogger::Log(" RDX=0x");
        serial_log_hex64(g_dump.rdx);
        SerialLogger::Log("\r\nRSI=0x");
        serial_log_hex64(g_dump.rsi);
        SerialLogger::Log(" RDI=0x");
        serial_log_hex64(g_dump.rdi);
        SerialLogger::Log(" RBP=0x");
        serial_log_hex64(g_dump.rbp);
        SerialLogger::Log("\r\nParams: 0x");
        serial_log_hex64(g_dump.param1);
        SerialLogger::Log(" 0x");
        serial_log_hex64(g_dump.param2);
        SerialLogger::Log(" 0x");
        serial_log_hex64(g_dump.param3);
        SerialLogger::Log(" 0x");
        serial_log_hex64(g_dump.param4);
        SerialLogger::Log("\r\nReason: ");
        if (g_dump.reason) SerialLogger::Log(g_dump.reason);
        if (g_dump.file) {
            SerialLogger::Log("\r\nFile: ");
            SerialLogger::Log(g_dump.file);
            SerialLogger::Log(" Line: ");
            SerialLogger::LogDec((int)g_dump.line);
        }
        SerialLogger::Log("\r\n=== END PANIC ===\r\n");
    }

    // persistent minidump support
    // we write a flat KuronoMiniDump to a fixed identity-mapped physical page
    // so a freshly-booted kernel can recover it from ram (kvfs is wiped on the
    // reboot the panic triggers). everything here is freestanding and avoids the
    // heap.

    // freestanding byte fill (no libc in the kernel).
    static void dump_memset(void* dst, uint8_t val, uint32_t len) {
        volatile uint8_t* p = (volatile uint8_t*)dst;
        for (uint32_t i = 0; i < len; i++) p[i] = val;
    }

    // freestanding byte copy.
    static void dump_memcpy(void* dst, const void* src, uint32_t len) {
        volatile uint8_t* d = (volatile uint8_t*)dst;
        const uint8_t* s = (const uint8_t*)src;
        for (uint32_t i = 0; i < len; i++) d[i] = s[i];
    }

    // copy a c-string into a fixed field, truncating and zero-padding.
    static void dump_copy_field(char* dst, uint32_t cap, const char* src) {
        uint32_t i = 0;
        if (src) {
            for (; i < cap - 1 && src[i]; i++) dst[i] = src[i];
        }
        for (; i < cap; i++) dst[i] = 0;
    }

    // x86-64 canonical address test: bits 63..47 must all match bit 47. A valid pointer is either
    // <= 0x00007FFF_FFFFFFFF or >= 0xFFFF8000_00000000. The stack walk stops at anything else.
    static bool dump_is_canonical(uint64_t a) {
        uint64_t hi = a >> 47;
        return hi == 0 || hi == 0x1FFFFu;
    }

    // days-from-epoch helpers, mirrored from timemanager::to_unix_s so the dump
    // is self-contained and does not depend on timer state that may be unsafe to
    // touch mid-panic.
    static bool dump_is_leap(uint16_t y) {
        return ((y % 4) == 0 && (y % 100) != 0) || ((y % 400) == 0);
    }
    static uint16_t dump_month_days(uint16_t y, uint8_t m) {
        static const uint8_t t[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
        if (m == 2) return (uint16_t)(t[1] + (dump_is_leap(y) ? 1 : 0));
        if (m >= 1 && m <= 12) return t[m - 1];
        return 30;
    }
    static uint32_t dump_to_unix(uint16_t year, uint8_t mon, uint8_t dom,
                                 uint8_t h, uint8_t m, uint8_t s) {
        if (year < 1970) return 0;
        uint32_t days = 0;
        for (uint16_t y = 1970; y < year; y++) days += (dump_is_leap(y) ? 366u : 365u);
        for (uint8_t mm = 1; mm < mon; mm++) days += dump_month_days(year, mm);
        if (dom > 0) days += (uint32_t)(dom - 1);
        return days * 86400u + (uint32_t)h * 3600u + (uint32_t)m * 60u + (uint32_t)s;
    }

    // the last lines of the serial log, from its ring in memory. they were read out of kvfs, which allocates and
    // takes locks: a cpu that was stopped with the heap lock in its hand kept them for ever, and the machine
    // never started again. returns bytes copied; *truncated: older ones were left out
    static uint32_t dump_collect_serial_tail(char* out, uint32_t cap, uint8_t* truncated) {
        *truncated = 0;
        if (cap == 0) return 0;
        const uint64_t tot = SerialLogger::StreamTotal();
        const uint32_t want = cap - 1;
        if (tot > want) *truncated = 1;
        const uint32_t got = SerialLogger::StreamRead(tot > want ? tot - want : 0, out, tot > want ? want : (uint32_t)tot);
        out[got] = 0;
        return got;
    }

    // walk the rbp chain: frame layout is [rbp] = saved rbp, [rbp+8] = return
    // address. stop on a null/non-canonical/non-increasing frame pointer.
    static uint32_t dump_walk_stack(uint64_t start_rbp, uint64_t* out, uint32_t max) {
        uint32_t n = 0;
        uint64_t rbp = start_rbp;
        uint64_t prev = 0;
        uint64_t cr3;
        __asm__ __volatile__("movq %%cr3, %0" : "=r"(cr3));
        // -O2 code keeps no frame pointers: rbp can hold any value, so only what the live tables map
        auto there = [&](uint64_t a) { return KernelVMM::QueryMappingInAddressSpace(cr3 & 0x000FFFFFFFFFF000ull, a & ~0xFFFull) != 0; };
        while (n < max && rbp != 0 && dump_is_canonical(rbp) && (rbp & 0x7) == 0) {
            // frame pointers grow downward as we recurse, so each saved rbp must
            // be strictly greater than the previous one; a non-increasing value
            // means we've fallen off into garbage.
            if (prev != 0 && rbp <= prev) break;
            if (!there(rbp) || !there(rbp + 15)) break;
            uint64_t ret = ((const uint64_t*)(uintptr_t)rbp)[1];
            if (ret == 0 || !dump_is_canonical(ret)) break;
            out[n++] = ret;
            prev = rbp;
            rbp = ((const uint64_t*)(uintptr_t)rbp)[0];
        }
        return n;
    }

    // populate and persist the minidump. called from kebugcheckex after the
    // panic screen renders but before reboot. registers that g_dump already
    // captured from the interrupt frame are preferred (they reflect the actual
    // fault context); r8-r15 and cr0/cr3/cr4 are read live here because g_dump
    // does not carry them.
    static void write_minidump() {
        // live register capture - used for r8-r15 unconditionally, and as a
        // fallback for the gp regs / rsp / rbp when this is a direct
        // kebugcheckex call (no interrupt frame, so g_dump's gp regs are 0).
        uint64_t l_rax, l_rbx, l_rcx, l_rdx, l_rsi, l_rdi, l_rbp, l_rsp;
        uint64_t l_r8, l_r9, l_r10, l_r11, l_r12, l_r13, l_r14, l_r15;
        __asm__ __volatile__("movq %%rax, %0" : "=r"(l_rax));
        __asm__ __volatile__("movq %%rbx, %0" : "=r"(l_rbx));
        __asm__ __volatile__("movq %%rcx, %0" : "=r"(l_rcx));
        __asm__ __volatile__("movq %%rdx, %0" : "=r"(l_rdx));
        __asm__ __volatile__("movq %%rsi, %0" : "=r"(l_rsi));
        __asm__ __volatile__("movq %%rdi, %0" : "=r"(l_rdi));
        __asm__ __volatile__("movq %%rbp, %0" : "=r"(l_rbp));
        __asm__ __volatile__("movq %%rsp, %0" : "=r"(l_rsp));
        __asm__ __volatile__("movq %%r8,  %0" : "=r"(l_r8));
        __asm__ __volatile__("movq %%r9,  %0" : "=r"(l_r9));
        __asm__ __volatile__("movq %%r10, %0" : "=r"(l_r10));
        __asm__ __volatile__("movq %%r11, %0" : "=r"(l_r11));
        __asm__ __volatile__("movq %%r12, %0" : "=r"(l_r12));
        __asm__ __volatile__("movq %%r13, %0" : "=r"(l_r13));
        __asm__ __volatile__("movq %%r14, %0" : "=r"(l_r14));
        __asm__ __volatile__("movq %%r15, %0" : "=r"(l_r15));

        // control registers read live (cr2 also lives in g_dump).
        uint64_t l_cr0, l_cr2, l_cr3, l_cr4;
        __asm__ __volatile__("movq %%cr0, %0" : "=r"(l_cr0));
        __asm__ __volatile__("movq %%cr2, %0" : "=r"(l_cr2));
        __asm__ __volatile__("movq %%cr3, %0" : "=r"(l_cr3));
        __asm__ __volatile__("movq %%cr4, %0" : "=r"(l_cr4));

        // the dump lives at a fixed identity-mapped physical address.
        KuronoMiniDump* d = (KuronoMiniDump*)(uintptr_t)MiniDump::PhysAddr();
        dump_memset(d, 0, sizeof(KuronoMiniDump));

        d->version   = 1;
        d->size      = (uint32_t)sizeof(KuronoMiniDump);
        d->stop_code = g_dump.stop_code;

        // timestamp from the rtc - self-contained cmos read.
        RTC::Date rd; RTC::Time rt;
        if (RTC::ReadDateTime(rd, rt)) {
            d->time_valid = 1;
            d->year   = rd.year;
            d->month  = rd.mon;
            d->day    = rd.dom;
            d->hour   = rt.h;
            d->minute = rt.m;
            d->second = rt.s;
            d->unix_time = dump_to_unix(rd.year, rd.mon, rd.dom, rt.h, rt.m, rt.s);
        }

        dump_copy_field(d->message, MiniDump::MSG_LEN, g_dump.reason);

        // prefer fault-context gp regs from g_dump (populated from the interrupt
        // frame); fall back to live values for direct bugchecks where they are
        // zero.
        const bool have_frame = (g_dump.rip != 0 || g_dump.rsp != 0);
        d->rax = have_frame ? g_dump.rax : l_rax;
        d->rbx = have_frame ? g_dump.rbx : l_rbx;
        d->rcx = have_frame ? g_dump.rcx : l_rcx;
        d->rdx = have_frame ? g_dump.rdx : l_rdx;
        d->rsi = have_frame ? g_dump.rsi : l_rsi;
        d->rdi = have_frame ? g_dump.rdi : l_rdi;
        d->rbp = have_frame ? g_dump.rbp : l_rbp;
        d->rsp = have_frame ? g_dump.rsp : l_rsp;
        // r8-r15 come from the fault frame when bugcheckfrominterrupt captured
        // them; otherwise fall back to the live values read above.
        const bool have_ext = g_dump.have_extended;
        d->r8  = have_ext ? g_dump.r8  : l_r8;
        d->r9  = have_ext ? g_dump.r9  : l_r9;
        d->r10 = have_ext ? g_dump.r10 : l_r10;
        d->r11 = have_ext ? g_dump.r11 : l_r11;
        d->r12 = have_ext ? g_dump.r12 : l_r12;
        d->r13 = have_ext ? g_dump.r13 : l_r13;
        d->r14 = have_ext ? g_dump.r14 : l_r14;
        d->r15 = have_ext ? g_dump.r15 : l_r15;
        d->rip    = g_dump.rip;
        d->rflags = have_frame ? g_dump.rflags : 0;

        d->cr0 = l_cr0;
        d->cr2 = g_dump.cr2 ? g_dump.cr2 : l_cr2;
        d->cr3 = l_cr3;
        d->cr4 = l_cr4;

        // stack trace: walk from the fault-context rbp when we have a frame,
        // else from the live rbp captured above.
        uint64_t walk_rbp = have_frame ? g_dump.rbp : l_rbp;
        d->frame_count = dump_walk_stack(walk_rbp, d->stack_trace, MiniDump::STACK_FRAMES);

        // recent serial log tail (best-effort; see helper).
        d->serial_len = dump_collect_serial_tail(d->serial_tail,
                                                 MiniDump::SERIAL_BYTES,
                                                 &d->serial_truncated);

        // publish the magic last so a reader never sees a half-written dump, and
        // flush caches so the post-reboot kernel observes the bytes.
        __asm__ __volatile__("sfence" ::: "memory");
        d->magic = MiniDump::MAGIC;
        __asm__ __volatile__("sfence; wbinvd" ::: "memory");

        SerialLogger::Log("KeBugCheckEx: minidump written (frames=");
        SerialLogger::LogDec((int)d->frame_count);
        SerialLogger::Log(", serial=");
        SerialLogger::LogDec((int)d->serial_len);
        SerialLogger::Log(")\r\n");
    }

    // the kos crash record names what crashed, where, the build and the kernel text
    // addresses. a second fault before it is written leaves only g_dump.
    volatile bool g_recorded = false;
    static void write_crash_record(bool brief) {
        static char rec[KPanicLog::SLOT_BYTES];
        KPanicLog::Buf o{rec, 0, sizeof(rec)};
        KPanicLog::Header(o, "panic");
        o.s("build "); o.x16(KPanicLog::BuildId()); o.c('\n');
        RTC::Date rd; RTC::Time rt;
        o.s("time ");
        if (RTC::ReadDateTime(rd, rt) && rd.year > 2000) {   // a vm without a set rtc reads 2000-00-00
            o.u(rd.year); o.c('-'); if (rd.mon < 10) o.c('0'); o.u(rd.mon); o.c('-'); if (rd.dom < 10) o.c('0'); o.u(rd.dom);
            o.c(' '); if (rt.h < 10) o.c('0'); o.u(rt.h); o.c(':'); if (rt.m < 10) o.c('0'); o.u(rt.m); o.c(':'); if (rt.s < 10) o.c('0'); o.u(rt.s);
        } else o.s("unknown");
        uint64_t up = Scheduler::NowMs();   // the clock of the log's [ms] stamps and ktest's uptime
        o.s(" uptime "); o.u(up / 1000); o.c('.'); o.u((up / 100) % 10); o.s(" s\n");
        o.s("reason "); o.s(g_dump.reason ? g_dump.reason : "(none)");
        o.s(" (stop "); o.x(g_dump.stop_code); o.s(", vector "); o.u(g_dump.vector);
        if (g_dump.file && !g_dump.have_extended) { o.s(", "); o.s(g_dump.file); o.c(':'); o.u(g_dump.line); }   // a fault frame's file is panic.cpp itself
        o.s(")\n");
        o.s("cpu "); o.u(g_panic_cpu); o.c('\n');
        Process* p = brief ? nullptr : Scheduler::GetCurrentProcess();
        o.s("process ");
        if (brief) o.s("(a second fault while this was written)");
        else if (p) { o.sn(p->name, 32); o.s(" pid "); o.u(p->pid); if (p->exe_path[0]) { o.s(" exe "); o.sn(p->exe_path, 120); } }
        else o.s("(kernel, no current process)");
        o.c('\n');
        o.s("rip "); o.x(g_dump.rip); o.s(" cs "); o.x(g_dump.cs); o.s(" rflags "); o.x(g_dump.rflags);
        o.s(" rsp "); o.x(g_dump.rsp); o.s(" ss "); o.x(g_dump.ss); o.c('\n');
        uint64_t cr3; __asm__ __volatile__("movq %%cr3, %0" : "=r"(cr3));
        o.s("cr2 "); o.x(g_dump.cr2); o.s(" err "); o.x(g_dump.error_code); o.s(" cr3 "); o.x(cr3); o.c('\n');
        o.s("regs rax="); o.x(g_dump.rax); o.s(" rbx="); o.x(g_dump.rbx); o.s(" rcx="); o.x(g_dump.rcx); o.s(" rdx="); o.x(g_dump.rdx);
        o.s(" rsi="); o.x(g_dump.rsi); o.s(" rdi="); o.x(g_dump.rdi); o.s(" rbp="); o.x(g_dump.rbp);
        if (g_dump.have_extended) {
            o.s(" r8="); o.x(g_dump.r8); o.s(" r9="); o.x(g_dump.r9); o.s(" r10="); o.x(g_dump.r10); o.s(" r11="); o.x(g_dump.r11);
            o.s(" r12="); o.x(g_dump.r12); o.s(" r13="); o.x(g_dump.r13); o.s(" r14="); o.x(g_dump.r14); o.s(" r15="); o.x(g_dump.r15);
        }
        o.c('\n');
        o.s("params "); o.x(g_dump.param1); o.c(' '); o.x(g_dump.param2); o.c(' '); o.x(g_dump.param3); o.c(' '); o.x(g_dump.param4); o.c('\n');
        // kernel text addresses on the stack, newest first: -O2 code keeps no
        // frame pointers, so a scan is the unwinder (stale frames show up too).
        // only through pages the live tables map.
        {
            uint64_t ts = (uint64_t)(uintptr_t)&kernel_text_start, te = (uint64_t)(uintptr_t)&kernel_text_end;
            o.s("stack");
            int hits = 0;
            if ((g_dump.cs & 3) == 0 && g_dump.rip >= ts && g_dump.rip < te) { o.c(' '); o.x(g_dump.rip); hits++; }
            uint64_t sp = g_dump.rsp & ~7ull, page = ~0ull;
            bool ok = !brief && dump_is_canonical(sp) && sp >= 0x1000;
            for (int w = 0; ok && w < 4096 && hits < 28; w++, sp += 8) {
                if ((sp & ~0xFFFull) != page) {
                    page = sp & ~0xFFFull;
                    if (!KernelVMM::QueryMappingInAddressSpace(cr3 & 0x000FFFFFFFFFF000ull, page)) break;
                }
                uint64_t v = *(const volatile uint64_t*)(uintptr_t)sp;
                if (v >= ts && v < te) { o.c(' '); o.x(v); hits++; }
            }
            o.c('\n');
        }
        // the record head goes to the serial log, the log tail is the lines above it
        uint32_t head = o.p;
        SerialLogger::Log("=== KCRASH RECORD ===\r\n");
        {
            char line[256]; uint32_t l = 0;
            for (uint32_t i = 0; i < head; i++) {
                if (rec[i] == '\n' || l + 1 >= sizeof(line)) { line[l] = 0; SerialLogger::Log(line); SerialLogger::Log("\r\n"); l = 0; if (rec[i] == '\n') continue; }
                line[l++] = rec[i];
            }
        }
        SerialLogger::Log("=== END KCRASH ===\r\n");
        o.s("log\n");
        KPanicLog::LogTail(o, 40);   // the 40 lines before this crash's dump
        KPanicLog::Commit(rec, o.p, true);
        g_recorded = true;
    }
    // KPANIC.LOG for `kos crash`, and KBOOT.CFG: this boot failed; a second early panic after a panic sends
    // the next boot to Recovery (bootcfg.h PanicNote).
    static void record_and_note(bool brief) {
        write_crash_record(brief);
        const int pn = BootCfg::PanicNote(g_dump.stop_code, Scheduler::NowMs());
        SerialLogger::Log(pn == 2 ? "KeBugCheckEx: KBOOT.CFG noted, the next boot starts Recovery\r\n"
                        : pn == 1 ? "KeBugCheckEx: KBOOT.CFG noted\r\n"
                                  : "KeBugCheckEx: KBOOT.CFG not noted (no file or busy)\r\n");
    }
    static PanicDump g_first;      // the crash itself, a second fault writes over g_dump

    // the text-mode panic screen: the gui vanishes and the machine drops to text,
    // flat dark red with light grey 8x16 vga text, left aligned, and an inverse
    // KURONO block. drawn straight into the framebuffer: no heap, no locks, no compositor.
    KScreen::Text g_tx;
    bool g_tx_on = false;          // the base screen is up
    int  g_tx_L = 2, g_tx_W = 72;  // left column, wrap width
    int  g_tx_status = 0;          // first of the four status rows
    uint64_t g_caller_rip = 0, g_caller_rsp = 0;   // a direct KeBugCheckEx call

    struct TxBuf {
        char b[200]; int p = 0;
        TxBuf() { b[0] = 0; }
        void c(char ch) { if (p < 198) { b[p++] = ch; b[p] = 0; } }
        void s(const char* t) { while (t && *t) c(*t++); }
        void sn(const char* t, int n) { for (int i = 0; i < n && t && t[i]; i++) c(t[i]); }
        void u(uint64_t v) { char t[24]; int k = 0; if (!v) t[k++] = '0'; while (v) { t[k++] = (char)('0' + v % 10); v /= 10; } while (k) c(t[--k]); }
        void x(uint64_t v) { s("0x"); static const char h[] = "0123456789ABCDEF"; bool on = false; for (int i = 15; i >= 0; i--) { int d = (int)((v >> (i * 4)) & 15); if (d || on || i == 0) { c(h[d]); on = true; } } }
        void x16(uint64_t v) { static const char h[] = "0123456789ABCDEF"; for (int i = 15; i >= 0; i--) c(h[(v >> (i * 4)) & 15]); }
    };

    // the cause as a capitalised name, from the stop code (cpu vectors mirror
    // the vector number).
    static const char* tx_cause(uint32_t sc) {
        switch (sc) {
            case StopCode::DIVIDE_BY_ZERO:        return "KERNEL_DIVIDE_ERROR";
            case StopCode::DEBUG_EXCEPTION:       return "KERNEL_DEBUG_TRAP";
            case StopCode::NMI:                   return "NMI_HARDWARE_FAILURE";
            case StopCode::BREAKPOINT:            return "KERNEL_BREAKPOINT";
            case StopCode::OVERFLOW:              return "KERNEL_OVERFLOW_TRAP";
            case StopCode::BOUND_RANGE_EXCEEDED:  return "KERNEL_BOUND_RANGE_EXCEEDED";
            case StopCode::INVALID_OPCODE:        return "KERNEL_INVALID_OPCODE";
            case StopCode::DEVICE_NOT_AVAILABLE:  return "KERNEL_FPU_NOT_AVAILABLE";
            case StopCode::DOUBLE_FAULT:          return "KERNEL_DOUBLE_FAULT";
            case StopCode::INVALID_TSS:           return "KERNEL_INVALID_TSS";
            case StopCode::SEGMENT_NOT_PRESENT:   return "KERNEL_SEGMENT_NOT_PRESENT";
            case StopCode::STACK_SEGMENT_FAULT:   return "KERNEL_STACK_SEGMENT_FAULT";
            case StopCode::GENERAL_PROTECTION:    return "KERNEL_MODE_GENERAL_PROTECTION";
            case StopCode::PAGE_FAULT:            return "KERNEL_MODE_PAGE_FAULT";
            case StopCode::X87_FP_EXCEPTION:      return "KERNEL_X87_FLOATING_POINT";
            case StopCode::ALIGNMENT_CHECK:       return "KERNEL_ALIGNMENT_CHECK";
            case StopCode::MACHINE_CHECK:         return "MACHINE_CHECK_EXCEPTION";
            case StopCode::SIMD_FP_EXCEPTION:     return "KERNEL_SIMD_FLOATING_POINT";
            case StopCode::VIRT_EXCEPTION:        return "VIRTUALIZATION_EXCEPTION";
            case StopCode::CONTROL_PROTECTION:    return "CONTROL_PROTECTION_FAULT";
            case StopCode::SECURITY_EXCEPTION:    return "SECURITY_EXCEPTION";
            case StopCode::HEAP_CORRUPTION:       return "KERNEL_HEAP_CORRUPTION";
            case StopCode::STACK_OVERFLOW_FAULT:  return "KERNEL_STACK_OVERFLOW";
            case StopCode::NULL_DEREFERENCE:      return "KERNEL_NULL_POINTER_DEREFERENCE";
            case StopCode::ASSERTION_FAILED:      return "KERNEL_ASSERTION_FAILED";
            case StopCode::OUT_OF_MEMORY:         return "KERNEL_OUT_OF_MEMORY";
            case StopCode::DRIVER_FAULT:          return "DRIVER_FAULT_IN_KERNEL";
            case StopCode::IRQ_NOT_LESS_OR_EQUAL: return "IRQ_NOT_LESS_OR_EQUAL";
            case StopCode::SCHEDULER_FAULT:       return "SCHEDULER_STATE_CORRUPT";
            case StopCode::VFS_CORRUPTION:        return "VFS_STATE_CORRUPT";
            case StopCode::VMM_FAULT:             return "VIRTUAL_MEMORY_FAULT";
            case StopCode::KMEMX_CORRUPTION:      return "KMEMX_PAGE_CORRUPTION";
            case StopCode::KERNEL_FATAL:          return "KERNEL_FATAL_ERROR";
            case StopCode::MANUAL_CRASH:          return "MANUALLY_INITIATED_CRASH";
            case StopCode::TRIPLE_FAULT_IMMINENT: return "FAULT_DURING_CRASH_HANDLING";
            case StopCode::WATCHDOG_TIMEOUT:      return "KERNEL_WATCHDOG_TIMEOUT";
            default: return "KERNEL_STOP";
        }
    }

    static bool tx_streq(const char* a, const char* b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }

    // the plain description and the one hint for this cause.
    static void tx_explain(const PanicDump& d, const char* who, char* out, int cap) {
        int p = 0;
        auto put = [&](const char* t) { while (t && *t && p < cap - 1) out[p++] = *t++; };
        bool test = who && (tx_streq(who, "panictest"));
        switch (d.stop_code) {
            case StopCode::PAGE_FAULT:
                put((d.error_code & 0x10) ? "The kernel jumped to memory that is not mapped while running "
                  : (d.error_code & 0x2) ? "The kernel wrote to memory that is not mapped while running "
                  : "The kernel read memory that is not mapped while running ");
                put(who); put(".");
                break;
            case StopCode::GENERAL_PROTECTION: put("The kernel used an invalid address or segment while running "); put(who); put("."); break;
            case StopCode::INVALID_OPCODE:     put("The kernel ran an instruction the processor does not accept while running "); put(who); put("."); break;
            case StopCode::DOUBLE_FAULT:       put("The kernel faulted while it was handling a fault, running "); put(who); put("."); break;
            case StopCode::MACHINE_CHECK:      put("The processor reported a hardware error."); break;
            case StopCode::NMI:                put("A non-maskable interrupt reported a hardware error."); break;
            default:
                put(d.reason && d.reason[0] ? d.reason : "The kernel stopped itself"); put(" (running "); put(who); put(").");
                break;
        }
        put("\n");
        if (test) { put("This stop was asked for on purpose (kurono.panictest=1). Nothing needs to be repaired."); }
        else switch (d.stop_code) {
            case StopCode::PAGE_FAULT:
            case StopCode::NULL_DEREFERENCE:
                put("If this screen appears again, restart with kurono.kls=global and check the disk with fsck from Recovery."); break;
            case StopCode::GENERAL_PROTECTION:
            case StopCode::INVALID_OPCODE:
                put("If this screen appears again, start the previous kernel from Recovery."); break;
            case StopCode::DOUBLE_FAULT:
            case StopCode::STACK_SEGMENT_FAULT:
            case StopCode::STACK_OVERFLOW_FAULT:
                put("If this screen appears again, start in Safe mode from Recovery."); break;
            case StopCode::MACHINE_CHECK:
            case StopCode::NMI:
                put("If this screen appears again, check the cooling and test the memory."); break;
            case StopCode::HEAP_CORRUPTION:
            case StopCode::OUT_OF_MEMORY:
            case StopCode::VMM_FAULT:
            case StopCode::KMEMX_CORRUPTION:
                put("If this screen appears again, start in Safe mode from Recovery and check the disk with fsck."); break;
            case StopCode::DRIVER_FAULT:
                put("If this screen appears again, Startup Repair in Recovery can turn the driver off."); break;
            case StopCode::SCHEDULER_FAULT:
            case StopCode::WATCHDOG_TIMEOUT:
                put("If this screen appears again, restart with kurono.kls=global or start in Safe mode from Recovery."); break;
            default:
                put("If this screen appears again, Startup Repair in Recovery can look for the cause."); break;
        }
        out[p] = 0;
    }

    // a qword of kernel memory, only through pages the live tables map.
    static bool tx_peek(uint64_t cr3, uint64_t va, uint64_t* v) {
        if (!dump_is_canonical(va) || va < 0x1000 || (va & 7)) return false;
        if (!KernelVMM::QueryMappingInAddressSpace(cr3 & 0x000FFFFFFFFFF000ull, va & ~0xFFFull)) return false;
        *v = *(const volatile uint64_t*)(uintptr_t)va;
        return true;
    }

    // the whole screen for `d`. details=false is the instant first frame
    // (nothing read from memory); details=true adds the process line and the
    // raw stack. the status rows stay empty until tx_status.
    __attribute__((force_align_arg_pointer))
    static void tx_draw(const PanicDump& d, bool details, uint64_t rip, uint64_t rsp) {
        if (!g_fb.valid) return;
        if (!details || !g_tx_on) {
            KScreen::Fb fb;
            fb.addr = g_fb.addr; fb.pitch = g_fb.pitch; fb.width = g_fb.width;
            fb.height = g_fb.height; fb.bpp = g_fb.bpp;
            KScreen::TextInit(g_tx, fb, KScreen::PANIC_BG, KScreen::TEXT_FG);
            if (!g_tx.cols) return;
            g_tx_L = g_tx.cols >= 90 ? 2 : 1;
            g_tx_W = g_tx.cols - g_tx_L - 1;
            if (g_tx_W > 72) g_tx_W = 72;
            KScreen::TextClear(g_tx);
            g_tx_on = true;
        }
        const KScreen::Text& t = g_tx;
        const int L = g_tx_L, W = g_tx_W;
        int row = 1;
        KScreen::TextPut(t, L, row, " KURONO ", true);
        row += 2;
        row = KScreen::TextWrap(t, L, row, "A fault has been detected and Kurono has been stopped to prevent damage to your files and disks.", W);
        row++;
        KScreen::TextPut(t, L, row++, tx_cause(d.stop_code));
        row++;
        Process* p = details ? Scheduler::GetCurrentProcess() : nullptr;
        char who[40]; int wn = 0;
        if (p && p->name[0]) { for (int i = 0; i < 32 && p->name[i] && wn < 38; i++) who[wn++] = p->name[i]; }
        else { const char* k = "the kernel"; while (*k) who[wn++] = *k++; }
        who[wn] = 0;
        static char expl[512];
        tx_explain(d, who, expl, sizeof(expl));
        // the detail frame lays out everything from here down again (the
        // explanation may wrap to more rows than the first frame kept).
        if (details) for (int r = row; r < t.rows; r++) KScreen::TextClearRow(t, r);
        if (details) row = KScreen::TextWrap(t, L, row, expl, W);
        else row += 3;
        row++;
        KScreen::TextPut(t, L, row++, "Technical information:");
        row++;
        char code[16];
        KScreen::PanicStopCode(d.stop_code, code);
        {
            TxBuf b;
            b.s("*** STOP: "); b.s(code); b.s(" ("); b.x(d.param1); b.s(", "); b.x(d.param2);
            b.s(", "); b.x(d.param3); b.s(", "); b.x(d.param4); b.s(")");
            KScreen::TextPut(t, L, row++, b.b);
        }
        uint64_t ts = (uint64_t)(uintptr_t)&kernel_text_start, te = (uint64_t)(uintptr_t)&kernel_text_end;
        {
            TxBuf b;
            b.s("***  kurono_base.elf - Address "); b.x16(rip); b.s(" base at "); b.x16(ts);
            KScreen::TextPut(t, L, row++, b.b);
        }
        {
            TxBuf b;
            b.s("***  ");
            if (rip >= ts && rip < te) { b.s("kurono_base.elf+"); b.x(rip - ts); }
            else b.s("outside the kernel image");
            if (d.file && !d.have_extended) {   // a fault frame's file is panic.cpp itself
                const char* f = d.file;
                for (const char* q = d.file; *q; q++) if (*q == '/') f = q + 1;
                b.s("  "); b.s(f); b.c(':'); b.u(d.line);
            }
            if (d.stop_code == StopCode::PAGE_FAULT) { b.s("  cr2 "); b.x(d.cr2); b.s(" err "); b.x(d.error_code); }
            b.s("   build "); b.x16(KPanicLog::BuildId());
            KScreen::TextPut(t, L, row++, b.b);
        }
        row++;
        if (details) {
            TxBuf b;
            b.s("Process: ");
            if (p) {
                b.sn(p->name[0] ? p->name : "?", 32);
                if (p->flags & PROCESS_FLAG_THREAD) { b.s("   PID "); b.u(p->parent_pid); b.s("   TID "); b.u(p->pid); }
                else { b.s("   PID "); b.u(p->pid); b.s("   TID "); b.u(p->pid); }
            } else b.s("(kernel, no current process)");
            b.s("   CPU "); b.u(g_panic_cpu); b.s(" of "); b.u(SMP::CpuCount());
            b.s("   Held: ");
            char held[96]; held[0] = 0;
            int nh = LockCheckPanicHeld(g_panic_cpu, held, sizeof(held));
            bool kls = LinuxSyscall::KlsHeldHere();
            if (kls) b.s("kls");
            if (nh) { if (kls) b.s(", "); b.s(held); }
            if (!kls && !nh) b.s("none known");
            KScreen::TextPut(t, L, row, b.b);
        }
        row += 2;
        if (details) {
            uint64_t cr3; __asm__ __volatile__("movq %%cr3, %0" : "=r"(cr3));
            uint64_t sp = rsp & ~7ull;
            for (int r = 0; r < 3; r++, row++) {
                TxBuf b;
                b.x16(sp + (uint64_t)r * 32); b.s(":");
                bool any = false;
                for (int k = 0; k < 4; k++) {
                    uint64_t v = 0;
                    b.s("  ");
                    if (tx_peek(cr3, sp + (uint64_t)r * 32 + (uint64_t)k * 8, &v)) { b.x16(v); any = true; }
                    else b.s("????????????????");
                }
                if (r == 0 && !any) { KScreen::TextPut(t, L, row, "(the stack is not readable)"); continue; }
                KScreen::TextPut(t, L, row, b.b);
            }
        } else row += 3;
        row++;
        if (row > t.rows - 4) row = t.rows - 4;
        if (row < 0) row = 0;
        g_tx_status = row;
        __asm__ __volatile__("sfence; mfence" ::: "memory");
    }

    // one of the four status rows under the dump.
    __attribute__((force_align_arg_pointer))
    static void tx_status(int i, const char* text) {
        if (!g_tx_on) return;
        KScreen::TextClearRow(g_tx, g_tx_status + i);
        KScreen::TextPut(g_tx, g_tx_L, g_tx_status + i, text);
    }

    // "Dumping physical memory to disk:  NN", the real progress of the crash
    // persistence steps (minidump page, KPANIC.LOG, KBOOT.CFG, KURONO.LOG).
    static void tx_dump(int pct) {
        if (pct > 100) pct = 100;
        TxBuf b;
        b.s("Dumping physical memory to disk: ");
        if (pct < 100) b.c(' ');
        if (pct < 10) b.c(' ');
        b.u((uint64_t)pct);
        tx_status(1, b.b);
        SerialLogger::Log("KeBugCheckEx: dump "); SerialLogger::LogDec(pct); SerialLogger::Log("\r\n");
    }

    static void draw_logo_small(uint32_t x, uint32_t y, uint32_t size) {
        if (size == 0) return;
        for (uint32_t dy = 0; dy < size; dy++) {
            uint32_t sy = (dy * LOGO_HEIGHT) / size;
            for (uint32_t dx = 0; dx < size; dx++) {
                uint32_t sx = (dx * LOGO_WIDTH) / size;
                uint32_t pixel = logo_data[sy * LOGO_WIDTH + sx];
                uint8_t alpha = (uint8_t)(pixel >> 24);
                if (alpha > 70) {
                    uint8_t r = (uint8_t)((pixel >> 16) & 0xFF);
                    uint8_t g = (uint8_t)((pixel >> 8) & 0xFF);
                    uint8_t b = (uint8_t)(pixel & 0xFF);
                    put_pixel(x + dx, y + dy, compose_color(r, g, b));
                }
            }
        }
    }

    // vga text-mode fallback: write panic info directly to 0xb8000
    // this is visible if the gpu is in vga text mode (or if qemu's internal
    // console uses text mode).  it's a last-resort safety net.
    static void vga_panic_fallback() {
        volatile uint16_t* vga = (volatile uint16_t*)(uintptr_t)0xB8000;
        const uint8_t attr_title = 0x4F;  // white on red
        const uint8_t attr_text  = 0x07;  // grey on black
        // clear screen
        for (int i = 0; i < 80*25; i++) vga[i] = (uint16_t)(attr_text << 8) | ' ';
        // row 0: title
        const char* title = "*** KURONO KERNEL PANIC ***";
        for (int i = 0; title[i]; i++) vga[i] = (uint16_t)(attr_title << 8) | (uint8_t)title[i];
        // row 2: stop code
        const char* sc_label = "StopCode: 0x";
        int col = 0;
        for (int i = 0; sc_label[i]; i++) vga[80*2 + col++] = (uint16_t)(attr_text << 8) | (uint8_t)sc_label[i];
        char sc_hex[9]; to_hex8(g_dump.stop_code, sc_hex);
        for (int i = 0; sc_hex[i]; i++) vga[80*2 + col++] = (uint16_t)(attr_text << 8) | (uint8_t)sc_hex[i];
        // row 3: reason
        if (g_dump.reason) {
            const char* r_label = "Reason: ";
            col = 0;
            for (int i = 0; r_label[i]; i++) vga[80*3 + col++] = (uint16_t)(attr_text << 8) | (uint8_t)r_label[i];
            for (int i = 0; g_dump.reason[i] && col < 79; i++) vga[80*3 + col++] = (uint16_t)(attr_text << 8) | (uint8_t)g_dump.reason[i];
        }
        // row 5: rip
        char rip_hex[17]; to_hex16(g_dump.rip, rip_hex);
        const char* rip_label = "RIP: 0x";
        col = 0;
        for (int i = 0; rip_label[i]; i++) vga[80*5 + col++] = (uint16_t)(attr_text << 8) | (uint8_t)rip_label[i];
        for (int i = 0; rip_hex[i]; i++) vga[80*5 + col++] = (uint16_t)(attr_text << 8) | (uint8_t)rip_hex[i];
        // row 7: system halted
        const char* halted = "SYSTEM HALTED - Rebooting soon";
        for (int i = 0; halted[i]; i++) vga[80*7 + i] = (uint16_t)(attr_title << 8) | (uint8_t)halted[i];
        asm volatile("wbinvd" ::: "memory");
    }

    static void render_panic_screen() {
        if (!g_fb.valid) {
            SerialLogger::Log("render_panic_screen: SKIPPED - fb not valid\r\n");
            return;
        }

        SerialLogger::Log("render_panic_screen: starting, addr=0x");
        SerialLogger::LogHex((uint32_t)(g_fb.addr >> 32));
        SerialLogger::LogHex((uint32_t)g_fb.addr);
        SerialLogger::Log("\r\n");

        // fill background black
        fill_rect(0, 0, g_fb.width, g_fb.height, compose_color(0, 0, 0));
        SerialLogger::Log("render_panic_screen: bg filled\r\n");

        uint32_t logo_size = (g_fb.width > 1280) ? 84 : 64;
        uint32_t left = 30;
        uint32_t top = 28;
        draw_logo_small(left, top, logo_size);

        char stop_hex[9];
        char rip_hex[17];
        char rsp_hex[17];
        char cr2_hex[17];
        char err_hex[17];
        char cs_hex[17];
        char rflags_hex[17];
        char rax_hex[17];
        char rbx_hex[17];
        char vec_dec[12];
        char line_dec[12];
        to_hex8(g_dump.stop_code, stop_hex);
        to_hex16(g_dump.rip, rip_hex);
        to_hex16(g_dump.rsp, rsp_hex);
        to_hex16(g_dump.cr2, cr2_hex);
        to_hex16(g_dump.error_code, err_hex);
        to_hex16(g_dump.cs, cs_hex);
        to_hex16(g_dump.rflags, rflags_hex);
        to_hex16(g_dump.rax, rax_hex);
        to_hex16(g_dump.rbx, rbx_hex);
        to_dec(g_dump.vector, vec_dec);
        to_dec(g_dump.line, line_dec);

        const uint32_t title_color = compose_color(210, 210, 210);
        const uint32_t text_color = compose_color(170, 170, 170);
        const uint32_t accent_color = compose_color(120, 170, 255);

        uint32_t tx = left + logo_size + 18;
        uint32_t ty = top + 4;

        for (int fade = 0; fade < 4; fade++) {
            uint8_t scale_v = (uint8_t)(80 + fade * 50);
            uint32_t ftitle = compose_color(scale_v, scale_v, scale_v);
            uint32_t ftext = compose_color(scale_v - 20, scale_v - 20, scale_v - 20);
            uint32_t faccent = compose_color((uint8_t)(40 + fade * 35), (uint8_t)(80 + fade * 35), (uint8_t)(120 + fade * 35));

            fill_rect(0, 0, g_fb.width, g_fb.height, compose_color(0, 0, 0));
            draw_logo_small(left, top, logo_size);

            draw_text(tx, ty, "KURONO KERNEL PANIC", ftitle, 3);
            draw_text(tx, ty + 30, "A FATAL KERNEL ERROR OCCURRED", ftext, 2);
            draw_text(tx, ty + 54, "STOP CODE:", faccent, 2);
            draw_text(tx + 132, ty + 54, stop_hex, ftitle, 2);

            // drain wc buffer so qemu's display refresh sees this frame
            __asm__ __volatile__("sfence; mfence" ::: "memory");
            busy_delay(4500000);
        }

        SerialLogger::Log("render_panic_screen: fade done, drawing final\r\n");
        draw_text(tx, ty, "KURONO KERNEL PANIC", title_color, 3);
        draw_text(tx, ty + 30, "A FATAL KERNEL ERROR OCCURRED", text_color, 2);
        draw_text(tx, ty + 54, "STOP CODE:", accent_color, 2);
        draw_text(tx + 132, ty + 54, stop_hex, title_color, 2);

        draw_text(tx, ty + 82, "REASON:", accent_color, 2);
        if (g_dump.reason) draw_text(tx + 94, ty + 82, g_dump.reason, text_color, 2);

        draw_text(tx, ty + 106, "RIP:", accent_color, 2);
        draw_text(tx + 52, ty + 106, rip_hex, text_color, 2);

        draw_text(tx, ty + 130, "RSP:", accent_color, 2);
        draw_text(tx + 52, ty + 130, rsp_hex, text_color, 2);

        draw_text(tx, ty + 154, "CR2:", accent_color, 2);
        draw_text(tx + 52, ty + 154, cr2_hex, text_color, 2);

        draw_text(tx, ty + 178, "VECTOR:", accent_color, 2);
        draw_text(tx + 88, ty + 178, vec_dec, text_color, 2);

        draw_text(tx + 156, ty + 178, "ERROR:", accent_color, 2);
        draw_text(tx + 238, ty + 178, err_hex, text_color, 2);

        draw_text(tx, ty + 202, "CS:", accent_color, 2);
        draw_text(tx + 40, ty + 202, cs_hex, text_color, 2);

        draw_text(tx + 240, ty + 202, "RFLAGS:", accent_color, 2);
        draw_text(tx + 336, ty + 202, rflags_hex, text_color, 2);

        draw_text(tx, ty + 226, "RAX:", accent_color, 2);
        draw_text(tx + 52, ty + 226, rax_hex, text_color, 2);

        draw_text(tx + 240, ty + 226, "RBX:", accent_color, 2);
        draw_text(tx + 292, ty + 226, rbx_hex, text_color, 2);

        draw_text(tx, ty + 250, "FILE:", accent_color, 2);
        if (g_dump.file) draw_text(tx + 64, ty + 250, g_dump.file, text_color, 2);

        draw_text(tx, ty + 274, "LINE:", accent_color, 2);
        draw_text(tx + 64, ty + 274, line_dec, text_color, 2);

        draw_text(tx, ty + 306, "SYSTEM PANIC RECOVERY", title_color, 2);

        // drain wc buffer + full memory fence - makes all pixel writes visible
        __asm__ __volatile__("sfence; mfence" ::: "memory");

        // issue wbinvd as an extra measure for whpx/hypervisor environments
        __asm__ __volatile__("wbinvd" ::: "memory");
    }

    // wait until `secs` real seconds after t0 (tsc, interrupts off), so a slow
    // full-screen redraw does not stretch the countdown.
    static void panic_wait_until(uint64_t t0, uint32_t secs) {
        uint64_t f = CPUDetect::GetInfo().frequency.tsc_frequency;
        if (f < 1000000ull || f > 20000000000ull) { panic_wait_1s(); return; }
        uint32_t lo, hi;
        for (;;) {
            Hyper::Beat();
            __asm__ __volatile__("pause; rdtsc" : "=a"(lo), "=d"(hi));
            if ((((uint64_t)hi << 32) | lo) - t0 >= f * secs) return;
        }
    }

    [[noreturn]] static void reboot_or_halt() {
        asm volatile("cli");
        // a fault during the countdown or a reset method re-enters here: go on
        // with the next reset method, no second countdown.
        static volatile uint32_t s_entered = 0;
        if (__atomic_exchange_n(&s_entered, 1u, __ATOMIC_ACQ_REL)) HAL::PanicReset();
        // bare metal has no serial port: get the log (panic dump included) onto
        // the kurono partition before the auto reboot wipes the screen.
        DiskLog::PanicFlush();
        if (!g_classic && g_fb.valid) {
            // the text screen stays 10 real seconds (time to read or photograph
            // it), then says "Restarting." and resets. no countdown: the dump
            // counter is the only thing that moves.
            uint32_t lo, hi;
            __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
            uint64_t t0 = ((uint64_t)hi << 32) | lo;
            panic_wait_until(t0, 10);
            tx_status(3, "Restarting.");
            SerialLogger::Log("KeBugCheckEx: rebooting now\r\n");
            panic_wait_until(t0, 11);
            Hyper::Died(g_dump.reason ? g_dump.reason : "kernel panic");   // comes back only without a hypervisor
            HAL::PanicReset();
        }
        for (uint32_t secs = 5; secs > 0; secs--) {
            render_panic_status(secs);
            panic_wait_1s();   // real seconds, was busy_delay(32000000)
        }

        render_panic_status(0);
        render_evacuation_screen();
        busy_delay(4000000);

        SerialLogger::Log("KeBugCheckEx: rebooting now\r\n");
        Hyper::Died(g_dump.reason ? g_dump.reason : "kernel panic");
        HAL::PanicReset();   // was HAL::Reboot (efi call, no per-step log)
    }
}

namespace KernelPanic {
    // display driver restore hook, see panic.h. nullptr = none.
    static DisplayRestoreHook g_display_restore = nullptr;
    void SetDisplayRestoreHook(DisplayRestoreHook fn) { g_display_restore = fn; }
    void RestoreDisplay() { DisplayRestoreHook fn = g_display_restore; g_display_restore = nullptr; if (fn) fn(); }
    void SetClassicScreen(bool on) { g_classic = on; }
    bool Panicking() { return g_panicking; }
    uint32_t PanicCpu() { return g_panic_cpu; }
    uint32_t LastRecoveredStopCode() { return g_recovered_stop; }
    bool GetFramebuffer(uint64_t* addr, uint32_t* pitch, uint32_t* width, uint32_t* height, uint8_t* bpp) {
        if (!g_fb.valid) return false;
        *addr = g_fb.addr; *pitch = g_fb.pitch; *width = g_fb.width; *height = g_fb.height; *bpp = g_fb.bpp;
        return true;
    }

    __attribute__((force_align_arg_pointer))
    void DrawPreview(int pct) {
        if (!g_fb.valid || g_panicking) return;
        PanicDump d = {};
        d.stop_code = StopCode::PAGE_FAULT;
        d.vector = 14;
        d.rip = (uint64_t)(uintptr_t)&KeBugCheckEx + 0x3a;
        d.cs = 8;
        __asm__ __volatile__("movq %%rsp, %0" : "=r"(d.rsp));
        d.cr2 = 0x3;
        d.error_code = 0;
        d.param1 = d.rip; d.param2 = 0; d.param3 = 0x3; d.param4 = 14;
        uint32_t keep_cpu = g_panic_cpu;
        g_panic_cpu = SMP::CpuIndex();
        g_tx_on = false;
        tx_draw(d, false, d.rip, d.rsp);
        tx_draw(d, true, d.rip, d.rsp);
        tx_status(0, "Writing crash record to KPANIC.LOG ...");
        TxBuf b;
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        b.s("Dumping physical memory to disk: ");
        if (pct < 100) b.c(' ');
        if (pct < 10) b.c(' ');
        b.u((uint64_t)pct);
        tx_status(1, b.b);
        if (pct >= 100) { tx_status(2, "Physical memory dump complete."); tx_status(3, "Restarting."); }
        g_tx_on = false;   // a real panic starts from a clear screen
        g_panic_cpu = keep_cpu;
    }

    void Initialize(multiboot_info_t* mbi) {
        g_fb = {};
        if (!mbi) {
            SerialLogger::Log("Panic::Init FAIL: mbi=null\r\n");
            return;
        }
        if ((mbi->flags & (1u << 12)) == 0) {
            SerialLogger::Log("Panic::Init FAIL: flags bit12 not set, flags=0x");
            SerialLogger::LogHex(mbi->flags);
            SerialLogger::Log("\r\n");
            return;
        }
        if (mbi->framebuffer_addr == 0) {
            SerialLogger::Log("Panic::Init FAIL: fb_addr=0\r\n");
            return;
        }
        if (mbi->framebuffer_width == 0 || mbi->framebuffer_height == 0) {
            SerialLogger::Log("Panic::Init FAIL: fb dimensions 0\r\n");
            return;
        }
        if (mbi->framebuffer_type == 2) {
            SerialLogger::Log("Panic::Init FAIL: EGA text mode\r\n");
            return;
        }
        if (mbi->framebuffer_bpp != 16 && mbi->framebuffer_bpp != 24 && mbi->framebuffer_bpp != 32) {
            SerialLogger::Log("Panic::Init FAIL: bad bpp=");
            SerialLogger::LogDec(mbi->framebuffer_bpp);
            SerialLogger::Log("\r\n");
            return;
        }
        g_fb.addr = mbi->framebuffer_addr;
        g_fb.pitch = mbi->framebuffer_pitch;
        g_fb.width = mbi->framebuffer_width;
        g_fb.height = mbi->framebuffer_height;
        g_fb.bpp = mbi->framebuffer_bpp;
        g_fb.valid = true;
        SerialLogger::Log("Panic::Init OK: fb=0x");
        SerialLogger::LogHex((uint32_t)(g_fb.addr >> 32));
        SerialLogger::LogHex((uint32_t)(g_fb.addr));
        SerialLogger::Log(" ");
        SerialLogger::LogDec(g_fb.width);
        SerialLogger::Log("x");
        SerialLogger::LogDec(g_fb.height);
        SerialLogger::Log("x");
        SerialLogger::LogDec(g_fb.bpp);
        SerialLogger::Log("\r\n");
    }

    void UpdateFramebuffer(uint64_t addr, uint32_t pitch,
                           uint32_t width, uint32_t height, uint8_t bpp) {
        if (addr == 0 || width == 0 || height == 0) return;
        if (bpp != 16 && bpp != 24 && bpp != 32) return;
        g_fb.addr = addr;
        g_fb.pitch = pitch;
        g_fb.width = width;
        g_fb.height = height;
        g_fb.bpp = bpp;
        g_fb.valid = true;
        SerialLogger::Log("Panic::UpdateFB: 0x");
        SerialLogger::LogHex((uint32_t)(addr >> 32));
        SerialLogger::LogHex((uint32_t)addr);
        SerialLogger::Log(" ");
        SerialLogger::LogDec(width);
        SerialLogger::Log("x");
        SerialLogger::LogDec(height);
        SerialLogger::Log("x");
        SerialLogger::LogDec(bpp);
        SerialLogger::Log("\r\n");
    }

    [[noreturn]] void KeBugCheckEx(uint32_t stop_code,
                                   uint64_t param1,
                                   uint64_t param2,
                                   uint64_t param3,
                                   uint64_t param4,
                                   const char* reason,
                                   const char* file,
                                   uint32_t line) {
        asm volatile("cli");
        if (!own_panic()) for (;;) asm volatile("cli; hlt");      // another cpu is already at it
        if (HotSwap::Watched()) {   // the kernel before this one comes back at once, with these words
            static char m[224];
            int n = 0;
            auto put = [&](const char* s) { while (s && *s && n < (int)sizeof(m) - 1) m[n++] = *s++; m[n] = 0; };
            auto hex = [&](uint64_t v) { put("0x"); bool on = false; for (int i = 60; i >= 0; i -= 4) { int d = (int)(v >> i) & 15; if (d || on || !i) { char c[2] = { (char)(d < 10 ? '0' + d : 'a' + d - 10), 0 }; put(c); on = true; } } };
            put("kernel panic: "); put(reason ? reason : "no reason given"); put(", code "); hex(stop_code);
            put(", at "); hex(g_dump.rip ? g_dump.rip : (uint64_t)(uintptr_t)__builtin_return_address(0));
            HotSwap::Fail(HOT_C_PANIC, m);
        }

        // a fatal dump must reach the wire even when the panicking cpu is the
        // one that was mid-line (SMAP stray access inside a print), or a parked
        // sibling holds the uart lock: raw mode bypasses the lock, buffered
        // line state and RuntimeLog mirror.
        SerialLogger::SetPanicRaw(true);
        Hyper::Busy(60);        // dump and disk take a while, that is no hang

        // put the original scanned-out surfaces back before any panic output
        // is drawn, so the screen shows the dump even when a driver redirected
        // the display engine to a compositor buffer. mmio only.
        if (g_display_restore) {
            DisplayRestoreHook fn = g_display_restore;
            g_display_restore = nullptr;   // one shot: never recurse on a fault
            fn();
        }

        g_dump.stop_code = stop_code;
        g_dump.param1 = param1;
        g_dump.param2 = param2;
        g_dump.param3 = param3;
        g_dump.param4 = param4;
        g_dump.reason = reason;
        g_dump.file = file;
        g_dump.line = line;

        if (g_panicking) {
            // say where the nested fault was before the dump is overwritten.
            SerialLogger::Log("KeBugCheckEx: reentry vector=");
            SerialLogger::LogDec((int)g_dump.vector);
            SerialLogger::Log(" rip=0x");
            serial_log_hex64(g_dump.rip);
            SerialLogger::Log("\r\n");
            g_dump.stop_code = StopCode::TRIPLE_FAULT_IMMINENT;
            g_dump.reason = "PANIC REENTRY - EMERGENCY EVACUATION";
            // a fault inside the drawing itself must not loop: from the second
            // reentry on, no drawing at all.
            static volatile uint32_t s_reentry = 0;
            if (__atomic_add_fetch(&s_reentry, 1u, __ATOMIC_ACQ_REL) > 1) reboot_or_halt();
            if (!g_recorded) {   // the first crash is the one to know about
                const PanicDump second = g_dump;
                g_dump = g_first;
                record_and_note(true);
                DiskLog::PanicFlush();
                g_dump = second;
            }
            vga_panic_fallback();
            if (g_classic || !g_fb.valid) render_evacuation_screen();
            else {
                if (!g_tx_on) tx_draw(g_dump, false, g_dump.rip ? g_dump.rip : g_caller_rip, g_dump.rsp ? g_dump.rsp : g_caller_rsp);
                tx_status(2, "A second fault happened while the crash was being recorded.");
            }
            WarmSwitch::PanicReturn(g_first.reason ? g_first.reason : "kernel panic");   // see below
            reboot_or_halt();
        }
        // a direct call has no fault frame: show where it was called from.
        g_caller_rip = (uint64_t)(uintptr_t)__builtin_return_address(0);
        __asm__ __volatile__("movq %%rsp, %0" : "=r"(g_caller_rsp));
        g_panic_cpu = SMP::CpuIndex();   // before g_panicking: the nmi park reads both
        g_first = g_dump;
        g_panicking = true;

        SerialLogger::Log("KeBugCheckEx: entered, stop=0x");
        SerialLogger::LogHex(stop_code);
        SerialLogger::Log("\r\n");

        // stop the other cpus, then put what is known on disk before any drawing:
        // a draw that hangs (or a reset that never comes) must not cost the log.
        try_halt_other_cpus();
        DiskLog::PanicFlush();
        // the record and the note first: they were written after the screens and the minidump, and a fault in one
        // of those took them along
        record_and_note(false);
        DiskLog::PanicFlush();

        // evacuation marker: get a bsod on screen immediately, before any
        // slower logging or secondary panic work begins.
        vga_panic_fallback();
        uint64_t shown_rip = g_dump.rip ? g_dump.rip : g_caller_rip;
        uint64_t shown_rsp = g_dump.rsp ? g_dump.rsp : g_caller_rsp;
        if (g_classic) render_evacuation_screen();
        else tx_draw(g_dump, false, shown_rip, shown_rsp);   // the text screen right away, nothing read from memory yet

        SerialLogger::Log("KeBugCheckEx: serial_dump\r\n");
        serial_dump();
        DiskLog::PanicFlush();   // the dump reaches KURONO.LOG before the detail screen

        // the vga text buffer is written too, so the message shows up in text mode.
        vga_panic_fallback();

        SerialLogger::Log("KeBugCheckEx: render_panic_screen (fb.valid=");
        SerialLogger::Log(g_fb.valid ? "YES" : "NO");
        SerialLogger::Log(")\r\n");
        if (g_classic) render_panic_screen();
        else {
            tx_draw(g_dump, true, shown_rip, shown_rsp);   // process, locks, raw stack
            tx_status(0, "Crash record written to KPANIC.LOG.");
            tx_dump(0);
        }

        // persist a full minidump to the reserved physical page so the next
        // boot can recover it after kvfs (and this panic's reboot) wipe ram.
        write_minidump();
        if (!g_classic) tx_dump(20);
        if (!g_classic) tx_dump(60);
        DiskLog::PanicFlush();
        if (!g_classic) tx_dump(80);

        // if kurono was entered through the warm switch, return to linux instead of
        // rebooting and write WSRESULT.TXT and the mailbox. it returns only without a jump-back entry.
        WarmSwitch::PanicReturn(g_dump.reason ? g_dump.reason : "kernel panic");

        // the dump also went to /var/crash/last.dmp, a file in ram that the restart below wipes, and writing it
        // needs the heap and its lock, which a stopped cpu may hold for ever.
        if (!g_classic) {
            tx_dump(100);
            tx_status(2, "Physical memory dump complete.");
        }
        SerialLogger::Log("KeBugCheckEx: render done, halting\r\n");
        reboot_or_halt();
    }

    [[noreturn]] void BugCheckFromInterrupt(InterruptFrame* frame, const char* exception_name) {
        uint32_t code = StopCode::KERNEL_FATAL;
        // an nmi while a panic is in progress is the panicking cpu's halt
        // request (try_halt_other_cpus): park here, and never overwrite the
        // dump of the real failure with this cpu's frame.
        if (frame && frame->vector == 2 && g_panicking) {
            for (;;) asm volatile("cli; hlt");
        }
        // and a cpu that fails in the same moment leaves the dump alone
        if (!own_panic()) for (;;) asm volatile("cli; hlt");
        if (!frame) {
            KeBugCheckEx(code, 0, 0, 0, 0, "UNKNOWN EXCEPTION", __FILE__, (uint32_t)__LINE__);
        }

        switch ((uint32_t)frame->vector) {
            case 0:  code = StopCode::DIVIDE_BY_ZERO; break;
            case 1:  code = StopCode::DEBUG_EXCEPTION; break;
            case 2:  code = StopCode::NMI; break;
            case 3:  code = StopCode::BREAKPOINT; break;
            case 4:  code = StopCode::OVERFLOW; break;
            case 5:  code = StopCode::BOUND_RANGE_EXCEEDED; break;
            case 6:  code = StopCode::INVALID_OPCODE; break;
            case 7:  code = StopCode::DEVICE_NOT_AVAILABLE; break;
            case 8:  code = StopCode::DOUBLE_FAULT; break;
            case 10: code = StopCode::INVALID_TSS; break;
            case 11: code = StopCode::SEGMENT_NOT_PRESENT; break;
            case 12: code = StopCode::STACK_SEGMENT_FAULT; break;
            case 13: code = StopCode::GENERAL_PROTECTION; break;
            case 14: code = StopCode::PAGE_FAULT; break;
            case 16: code = StopCode::X87_FP_EXCEPTION; break;
            case 17: code = StopCode::ALIGNMENT_CHECK; break;
            case 18: code = StopCode::MACHINE_CHECK; break;
            case 19: code = StopCode::SIMD_FP_EXCEPTION; break;
            case 20: code = StopCode::VIRT_EXCEPTION; break;
            case 21: code = StopCode::CONTROL_PROTECTION; break;
            case 30: code = StopCode::SECURITY_EXCEPTION; break;
            default: code = StopCode::KERNEL_FATAL; break;
        }

        g_dump.vector = (uint32_t)frame->vector;
        g_dump.rip = frame->rip;
        g_dump.cs = frame->cs;
        g_dump.rsp = frame->rsp;
        g_dump.ss = frame->ss;
        g_dump.rflags = frame->rflags;
        g_dump.cr2 = frame->cr2;
        g_dump.error_code = frame->error_code;
        g_dump.rax = frame->rax;
        g_dump.rbx = frame->rbx;
        g_dump.rcx = frame->rcx;
        g_dump.rdx = frame->rdx;
        g_dump.rsi = frame->rsi;
        g_dump.rdi = frame->rdi;
        g_dump.rbp = frame->rbp;
        // extended regs from the fault frame for the minidump.
        g_dump.r8  = frame->r8;
        g_dump.r9  = frame->r9;
        g_dump.r10 = frame->r10;
        g_dump.r11 = frame->r11;
        g_dump.r12 = frame->r12;
        g_dump.r13 = frame->r13;
        g_dump.r14 = frame->r14;
        g_dump.r15 = frame->r15;
        g_dump.have_extended = true;

        KeBugCheckEx(code,
                     frame->rip,
                     frame->error_code,
                     frame->cr2,
                     frame->vector,
                     exception_name ? exception_name : "CPU EXCEPTION",
                     __FILE__,
                     (uint32_t)__LINE__);
    }

    bool ScanCrashDumpAtBoot() {
        // the dump (if any) survives at this fixed identity-mapped physical
        // address across the panic-triggered reboot.
        volatile KuronoMiniDump* d = (volatile KuronoMiniDump*)(uintptr_t)MiniDump::PhysAddr();

        // make sure we observe whatever the crashing kernel flushed.
        __asm__ __volatile__("mfence" ::: "memory");
        if (d->magic != MiniDump::MAGIC) {
            return false;  // no prior crash to recover
        }
        g_recovered_stop = d->stop_code;

        // sanity-clamp the recorded size so a corrupt header can't make us copy
        // past the reserved region.
        uint32_t copy_len = d->size;
        if (copy_len == 0 || copy_len > MiniDump::MAX_BYTES) {
            copy_len = (uint32_t)sizeof(KuronoMiniDump);
        }

        // build /var/log/kurono_crash_<timestamp>.dmp. fall back to a fixed
        // suffix when the rtc timestamp was not valid at panic time.
        char ts[12];
        if (d->time_valid && d->unix_time != 0) {
            to_dec(d->unix_time, ts);
        } else {
            ts[0] = '0'; ts[1] = 0;
        }

        char path[64];
        const char* prefix = "/var/log/kurono_crash_";
        uint32_t pi = 0;
        for (uint32_t i = 0; prefix[i] && pi < sizeof(path) - 1; i++) path[pi++] = prefix[i];
        for (uint32_t i = 0; ts[i] && pi < sizeof(path) - 1; i++) path[pi++] = ts[i];
        const char* suffix = ".dmp";
        for (uint32_t i = 0; suffix[i] && pi < sizeof(path) - 1; i++) path[pi++] = suffix[i];
        path[pi] = 0;

        bool written = false;
        if (KVFS::GetRoot()) {
            KVFS::Mkdirs("/var/log");
            // KuronoMiniDump is a flat pod - cast away volatile for the copy; the
            // crashing kernel has long since finished writing it.
            int r = KVFS::WriteFile(path, (const void*)(uintptr_t)MiniDump::PhysAddr(), copy_len);
            written = (r >= 0);
            if (written) {
                SerialLogger::Log("ScanCrashDumpAtBoot: recovered crash dump to ");
                SerialLogger::Log(path);
                SerialLogger::Log("\r\n");
            } else {
                SerialLogger::Log("ScanCrashDumpAtBoot: KVFS write FAILED for ");
                SerialLogger::Log(path);
                SerialLogger::Log("\r\n");
            }
        } else {
            SerialLogger::Log("ScanCrashDumpAtBoot: KVFS not ready, skipping copy\r\n");
        }

        // clear the magic so the dump is recovered exactly once, regardless of
        // whether the kvfs copy succeeded - leaving a stale magic would re-fire
        // the recovery notice on every subsequent boot. a store fence is enough
        // here: a full cache flush is only needed on the write side (which must
        // reach ram before the panic reboot).
        d->magic = 0;
        __asm__ __volatile__("sfence" ::: "memory");

        return true;
    }
}

// Stack canary support
// Compiled freestanding code uses -fno-stack-protector, but third-party
// objects (precompiled crt0, llvm runtimes, etc.) may emit canary checks.
// Provide the symbols so linking succeeds and any actual canary failure
// routes to the kernel panic path with a real BSOD.
extern "C" {
    uintptr_t __stack_chk_guard = 0xDEADC0DE5A5A5A5AULL;

    void __stack_chk_fail(void) {
        KernelPanic::KeBugCheckEx(StopCode::SECURITY_EXCEPTION,
                                   0, 0, 0, 0,
                                   "stack smashing detected (__stack_chk_fail)",
                                   __FILE__, (uint32_t)__LINE__);
        for (;;) __asm__ __volatile__("cli; hlt");
    }
    void __stack_chk_fail_local(void) { __stack_chk_fail(); }
}

// KASLR offset bookkeeping.
// The kernel image is not relocated at boot, since the linker script fixes it at -2 GB. This
// returns a synthetic random offset, so /proc/kallsyms and similar consumers see addresses that
// change from boot to boot. Real KASLR is planned in kurono_boot.asm, before the jump to kernel_main.
extern "C" uint64_t kernel_kaslr_offset(void) {
    static uint64_t off = 0;
    if (!off) {
        uint64_t tsc;
        __asm__ __volatile__("rdtsc" : "=A"(tsc));
        off = (tsc & 0x1FFFFFu) & ~0xFFFu;
        if (!off) off = 0x100000;
    }
    return off;
}
