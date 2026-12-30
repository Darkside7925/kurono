#include "fault_screen.h"
#include "../faultscreen/player.h"
#include "../hyper/hyper.h"
#include "../hyper/load.h"
#include "../kernel/panic.h"
#include "../kernel/pmm.h"
#include "../kernel/time.h"
#include "../drivers/disklog.h"
#include "../drivers/keyboard.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../drivers/usb.h"
#include "../fs/datafs.h"
#include "../hal/hal.h"
#include "../proc/scheduler.h"
#include "../proc/smp.h"
#include "bootcfg.h"
#include "../system/ui_config.h"
#include "power.h"
#include "error_screen.h"
#include "../drivers/intel_flip.h"
#include "../drivers/graphics.h"
#include "../drivers/mouse.h"
#include "../proc/kernel_processes.h"

namespace FaultScreen {
volatile int g_job = 0;

namespace {
const char* const NAMES[4] = { "bend", "door", "shelter", "pool" };
const char* const FILES[4] = { "FBEND   PIC", "FDOOR   PIC", "FSHELTERPIC", "FPOOL   PIC" };
bool g_off = false, g_show = false, g_noted = false;
bool g_drill = false;                   // the desktop is alive underneath
int  g_force = -1;
char g_text[1200];

struct Mem { uint8_t* p; uint64_t n; };
Mem g_file, g_mem, g_back, g_works;
FsPlayer* g_player = nullptr;
FsTarget  g_screen, g_draw;             // the frame buffer; where a frame is drawn first
volatile uint64_t g_power_by = 0;       // the machine is off at this time, whatever happens

bool take(Mem* m, uint64_t n) {
    void* q = PMM::AllocBytes(n);
    if (!q) return false;
    m->p = (uint8_t*)PMM::PhysToVirt(PMM::VirtToPhys(q)); m->n = n;
    return true;
}
void give(Mem* m) {
    if (m->p) PMM::FreeContiguous(PMM::VirtToPhys((uint64_t)(uintptr_t)m->p), (size_t)((m->n + PAGE_SIZE - 1) / PAGE_SIZE));
    m->p = nullptr; m->n = 0;
}
bool still() { return UIConfig::Int("compositor.reduced_motion", 0) != 0; }   // settings, accessibility
uint32_t now() { return (uint32_t)Timer::GetRealMs64(); }

// rows for every idle cpu.
constexpr int HELPERS = 8;
constexpr uint32_t BAND = 24;
volatile uint32_t g_row, g_inside;
volatile uint32_t g_slots;              // which work areas are taken

void rows(uint8_t* work) {
    for (;;) {
        uint32_t y = __atomic_fetch_add(&g_row, BAND, __ATOMIC_ACQ_REL);
        if (y >= g_draw.h) return;
        fs_rows(g_player, &g_draw, y, y + BAND, work);
    }
}

void draw(uint32_t t) {
    if (fs_is_plain(g_player) || !g_works.p) fs_frame(g_player, &g_draw, t);
    else {
        fs_begin(g_player, t);
        __atomic_store_n(&g_row, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&g_job, g_power_by ? 3 : 1, __ATOMIC_SEQ_CST);   // 2: watch the clock
        uint32_t n = SMP::OnlineCount();
        for (uint32_t i = 1; i < n && i <= HELPERS; i++) SMP::KickOneIdle();
        rows(g_works.p);
        __atomic_store_n(&g_job, g_power_by ? 2 : 0, __ATOMIC_SEQ_CST);
        while (__atomic_load_n(&g_inside, __ATOMIC_SEQ_CST)) __builtin_ia32_pause();
        fs_end(g_player, &g_draw, t);
    }
    if (g_draw.pixels == g_screen.pixels) return;
    const uint32_t line = g_screen.w * g_screen.bytes;
    for (uint32_t y = 0; y < g_screen.h; y++) {
        void* d = (uint8_t*)g_screen.pixels + (uint64_t)y * g_screen.stride; const void* s = (uint8_t*)g_draw.pixels + (uint64_t)y * g_draw.stride;
        uint64_t c = line / 8, r = line % 8;
        __asm__ __volatile__("rep movsq; mov %3, %2; rep movsb" : "+D"(d), "+S"(s), "+c"(c) : "r"(r) : "memory");
    }
    __asm__ __volatile__("sfence" ::: "memory");
}

// keys, straight from the driver. nothing else reads them yet.
volatile uint32_t g_kh, g_kt;
uint8_t g_keys[16];
void on_key(::Key k, char c, bool pressed) {
    if (!pressed) return;
    uint8_t v = k == KEY_UP || k == KEY_LEFT ? 1 : k == KEY_DOWN || k == KEY_RIGHT ? 2 : k == KEY_ESC ? 3 : (c == '\n' || c == '\r' || c == ' ') ? 4 : (c == 't' || c == 'T') ? 5 : 0;
    if (!v || g_kh - g_kt >= 16) return;
    g_keys[g_kh % 16] = v;
    __atomic_store_n(&g_kh, g_kh + 1, __ATOMIC_RELEASE);
}
uint8_t key() {
    // the input process polls the devices and the timekeeper owns the clock then
    if (g_drill) {
        KernelProcesses::GuiIsHere();           // the gui is here, nobody else has to draw
        if (g_kt == __atomic_load_n(&g_kh, __ATOMIC_ACQUIRE)) return 0;
        return g_keys[g_kt++ % 16];
    }
    uint32_t el = Timer::ElapsedSinceLast();
    if (el) TimeManager::AdvanceByMs(el);
    Scheduler::Tick();
    Keyboard::Poll();
    USB::PollHID();
    while (Keyboard::HasChar()) (void)Keyboard::GetChar();      // seen by on_key already
    if (g_kt == __atomic_load_n(&g_kh, __ATOMIC_ACQUIRE)) return 0;
    return g_keys[g_kt++ % 16];
}

bool open() {
    if (g_player) return true;
    uint64_t addr; uint32_t pitch, w, h; uint8_t bpp;
    if (!KernelPanic::GetFramebuffer(&addr, &pitch, &w, &h, &bpp) || !addr || (bpp != 32 && bpp != 24 && bpp != 16)) return false;
    g_screen = { (void*)(uintptr_t)addr, w, h, pitch, (uint8_t)(bpp / 8), 16, 8, 0 };
    g_draw = g_screen;
    if (take(&g_back, (uint64_t)w * h * g_screen.bytes)) { g_draw.pixels = g_back.p; g_draw.stride = w * g_screen.bytes; }
    // any place, then the others in turn: a missing or damaged file is no reason for the plain screen
    const int first = g_force >= 0 ? g_force : (int)((__builtin_ia32_rdtsc() >> 8) % 4);
    int got = -1;
    for (int i = 0; i < 4 && got < 0 && DiskLog::Ready(); i++) {
        const int n = (first + i) % 4; uint64_t size = 0;
        if (g_force >= 0 && i) break;
        const int st = DiskLog::StatRootFile(FILES[n], &size);
        if (st || size < 1024 || size > (16u << 20) || !take(&g_file, size)) {
            // which of the two it was, the plain screen alone does not tell
            SerialLogger::Log("[faultscreen] "); SerialLogger::Log(NAMES[n]); SerialLogger::Log(st ? ": no file, " : ": no memory, size "); SerialLogger::LogDec(st ? st : (int)size); SerialLogger::Log("\r\n");
            continue;
        }
        uint32_t need = DiskLog::ReadRootFileAt(FILES[n], 0, g_file.p, size) == (int64_t)size ? fs_need(g_file.p, (uint32_t)size) : 0;
        if (need && take(&g_mem, need)) g_player = fs_init(g_mem.p, need, g_file.p, (uint32_t)size, still(), now());
        if (g_player && !fs_is_plain(g_player)) { got = n; break; }
        SerialLogger::Log("[faultscreen] "); SerialLogger::Log(NAMES[n]); SerialLogger::Log(need ? ": not enough memory\r\n" : ": the file is damaged\r\n");
        g_player = nullptr; give(&g_mem); give(&g_file);
    }
    if (!g_player) {
        if (!take(&g_mem, FS_MIN)) { give(&g_back); return false; }
        g_player = fs_init(g_mem.p, FS_MIN, nullptr, 0, still(), now());
    } else {
        uint32_t n = SMP::OnlineCount(); if (n > HELPERS) n = HELPERS;
        take(&g_works, (uint64_t)((fs_work() + 63) & ~63u) * n);
    }
    SerialLogger::Log("[faultscreen] place "); SerialLogger::Log(got >= 0 ? NAMES[got] : "plain");
    SerialLogger::Log(" on "); SerialLogger::LogDec((int)w); SerialLogger::Log("x"); SerialLogger::LogDec((int)h); SerialLogger::Log("\r\n");
    return true;
}

// the packed letters are few: no brackets, no signs
void readable(char* d, uint32_t cap, const char* s) {
    uint32_t n = 0;
    for (; s && *s && n + 1 < cap; s++) {
        char c = *s;
        if (c == '(' || c == ')' || c == '[' || c == ']' || c == ';') c = ',';
        else if (c == '_' || c == '=' || c == '\t') c = ' ';
        else if (c == '\r' || c == '"' || c == '`' || c == '*') continue;
        d[n++] = c;
    }
    d[n] = 0;
}

bool same(const char* a, const char* b) { while (*b && *a == *b) { a++; b++; } return !*b && (!*a || *a == ' '); }

void frames(uint32_t ms) {              // the picture lives on for a while
    for (uint32_t t0 = now(); now() - t0 < ms; ) { (void)key(); draw(now()); }
}
}  // namespace

void Parse(const char* s) {
    for (const char* p = s; p && *p; p++) {
        if (p != s && p[-1] != ' ') continue;
        if (same(p, "kurono.faultscreen=0")) g_off = true;
        if (same(p, "kurono.faultscreen.show=1")) g_show = true;
        static const char key[] = "kurono.faultscreen=";
        uint32_t i = 0; while (key[i] && p[i] == key[i]) i++;
        if (!key[i]) for (int n = 0; n < 4; n++) if (same(p + i, NAMES[n])) g_force = n;
    }
}
bool On() { return !g_off; }
bool Drilling() { return __atomic_load_n(&g_drill, __ATOMIC_ACQUIRE); }
bool Noted() { return g_noted; }
bool Wanted() { return !g_off && (g_noted || g_show); }
void NoteStop(const char* t) { g_noted = true; readable(g_text, sizeof(g_text), t); }
const char* Details() { return g_text; }

void ApService() {
    // a drawing that hangs must not keep the machine on
    if (g_power_by && Timer::GetRealMs64() > g_power_by) HAL::PowerOff();
    __atomic_add_fetch(&g_inside, 1u, __ATOMIC_SEQ_CST);
    if ((__atomic_load_n(&g_job, __ATOMIC_SEQ_CST) & 1) && __atomic_load_n(&g_row, __ATOMIC_ACQUIRE) < g_draw.h) {
        const uint32_t each = (fs_work() + 63) & ~63u, n = (uint32_t)(g_works.n / each);
        for (uint32_t i = 1; i < n; i++) {
            if (__atomic_fetch_or(&g_slots, 1u << i, __ATOMIC_ACQ_REL) & (1u << i)) continue;
            rows(g_works.p + (uint64_t)i * each);
            __atomic_fetch_and(&g_slots, ~(1u << i), __ATOMIC_ACQ_REL);
            break;
        }
    }
    __atomic_sub_fetch(&g_inside, 1u, __ATOMIC_SEQ_CST);
}

void HandToHypervisor() {
    if (!Hyper::Active() || g_off) return;
    if (Hyper::Call(HV_CALL_COUNT, HV_COUNT_BACK)) return;      // it has them since the first start
    // plain memory of the pool: kurono uses it like any other, it counts only when it is dead
    uint64_t room = 0;
    for (uint64_t mb = 224; mb >= 32 && !room; mb -= 16) {
        Mem m = { nullptr, 0 };
        if (!take(&m, mb << 20)) continue;
        const uint64_t pa = PMM::VirtToPhys((uint64_t)(uintptr_t)m.p);
        give(&m);
        if (Hyper::Call(HV_CALL_ROOM, pa, mb << 20) == 0) room = mb << 20;
    }
    // in there go the unpacked pictures, one frame and what each cpu needs; a place that is
    // too big for this machine is passed over
    uint64_t addr = 0; uint32_t pitch = 0, w = 0, h = 0; uint8_t bpp = 0;
    KernelPanic::GetFramebuffer(&addr, &pitch, &w, &h, &bpp);
    const uint64_t rest = (uint64_t)w * h * 4 + 4ull * fs_work() + (1u << 20);
    const int first = g_force >= 0 ? g_force : (int)((__builtin_ia32_rdtsc() >> 8) % 4);
    uint64_t len = 0; int n = 0;
    for (int i = 0; i < 4 && !len && DiskLog::Ready() && !(g_force >= 0 && i); i++) {
        uint64_t size = 0; n = (first + i) % 4;
        if (DiskLog::StatRootFile(FILES[n], &size) || size < 1024 || size > HV_PIC_BYTES || !take(&g_file, size)) continue;
        const uint32_t need = DiskLog::ReadRootFileAt(FILES[n], 0, g_file.p, size) == (int64_t)size ? fs_need(g_file.p, (uint32_t)size) : 0;
        if (need && need + rest <= room) len = size;
        else give(&g_file);
    }
    const uint64_t t0 = Timer::GetRealMs64(), c0 = __builtin_ia32_rdtsc();
    while (Timer::GetRealMs64() < t0 + 20) __builtin_ia32_pause();
    const uint64_t ms = Timer::GetRealMs64() - t0, ticks = (__builtin_ia32_rdtsc() - c0) / (ms ? ms : 1);
    uint16_t a = 0, b = 0; uint8_t ta = 0, tb = 0;
    if (HAL::GetAcpiOff(&a, &b, &ta, &tb)) Hyper::Call(HV_CALL_POWER, a | ((uint64_t)b << 16) | ((uint64_t)ta << 32) | ((uint64_t)tb << 40));
    const bool ok = Hyper::Call(HV_CALL_PICTURE, len ? PMM::VirtToPhys((uint64_t)(uintptr_t)g_file.p) : 0, len, ticks | ((uint64_t)still() << 63)) == 0;
    SerialLogger::Log(ok ? "[faultscreen] the hypervisor has " : "[faultscreen] the hypervisor did not take "); SerialLogger::Log(len ? NAMES[n] : "the plain screen"); SerialLogger::Log("\r\n");
    give(&g_file);
}

Choice Show(const char* details, uint32_t auto_ms, const char* again) {
    if (!open()) return TOOLS;
    static char text[sizeof(g_text) + 64];
    readable(text, sizeof(text), details && *details ? details : "Nothing happened. This screen was opened to look at it.\nEscape: back.");
    fs_details(g_player, text);
    if (again) fs_failed(g_player, again, now());
    if (!g_drill) Keyboard::FlushBuffers();
    // the screen borrows the keyboard. every way out gives it back: the boot goes on to the desktop
    // after this, and without it no app got a key for the whole session
    struct Borrowed { Keyboard::KeyCallback was = Keyboard::GetCallback(); ~Borrowed() { Keyboard::SetCallback(was); } } borrowed;
    if (g_drill) fs_can(g_player, FS_REBUILD, false);
    g_kt = __atomic_load_n(&g_kh, __ATOMIC_ACQUIRE);
    Keyboard::SetCallback(on_key);
    const uint32_t opened = now(); uint32_t shown = 0, last = opened; bool touched = false, told = false; FsAct due = FS_NONE;
    for (;;) {
        while (uint8_t k = key()) {
            touched = true;
            if (k == 5) { if (fs_running(g_player) == FS_NONE || fs_running(g_player) == FS_WHAT) return TOOLS; continue; }
            fs_key(g_player, k == 1 ? FS_UP : k == 2 ? FS_DOWN : k == 3 ? FS_BACK : FS_ENTER, now());
        }
        const uint32_t t = now();
        // a drill opens "what happened" by itself, so the words are read
        if (g_drill && !touched && !told && t - opened >= 3500) {
            told = true;
            fs_key(g_player, FS_DOWN, t);
            fs_key(g_player, FS_ENTER, t);
        }
        if (g_drill && told && !touched && auto_ms && t - opened >= auto_ms) return RESTORE;
        if (!g_drill && auto_ms && !touched && t - opened >= auto_ms) {
            touched = true;
            SerialLogger::Log("[faultscreen] no key: going on\r\n");
            fs_key(g_player, FS_ENTER, t);
        }
        if (FsAct a = fs_due(g_player, t)) {
            due = a;
            SerialLogger::Log("[faultscreen] choice "); SerialLogger::LogDec((int)a); SerialLogger::Log("\r\n");
            if (a == FS_OFF && !g_drill) {
                g_power_by = Timer::GetRealMs64() + (3000 - FS_REGRET);
                BootCfg::CleanRestart();
                DataFs::SyncAll();
                DiskLog::Flush();
            }
        }
        draw(now());
        shown++;
        if (now() - last >= 5000) {
            SerialLogger::Log("[faultscreen] "); SerialLogger::LogDec((int)(shown * 1000 / (now() - last))); SerialLogger::Log(" frames a second\r\n");
            shown = 0; last = now();
        }
        if (due == FS_OFF && g_drill && fs_over(g_player, now())) return OFF;
        if (due == FS_OFF && fs_over(g_player, now())) { SerialLogger::Log("[faultscreen] power off\r\n"); HAL::PowerOff(); }
        if (due == FS_RESTORE && fs_over(g_player, now())) return RESTORE;
        if (due == FS_REBUILD) return REBUILD;
        if (g_drill) { Scheduler::SleepMs(now() - t < 14 ? 15 - (now() - t) : 1); continue; }
        while (now() - t < 15) __builtin_ia32_pause();
    }
}

void Step(uint32_t part) {
    if (!g_player) {        // chosen on the hypervisor's screen: go on here where its light went out
        if (!open()) return;
        fs_key(g_player, FS_DOWN, now());
        fs_key(g_player, FS_ENTER, now());
        frames(900);
    }
    // the light goes out first, that belongs to the choice; then a lamp for each step
    static uint32_t begun = 0;
    if (!begun) { begun = 1; frames(700); }
    fs_progress(g_player, part, now());
    frames(700);
}
void Finish() {
    if (!g_player) return;
    fs_progress(g_player, 4096, now()); frames(600);
    fs_done(g_player, now());
    while (!fs_over(g_player, now())) frames(16);
}
// the drill.
static volatile uint32_t g_ask = 0;     // the ms it starts at, 0 = none
static volatile int g_ask_place = -1;

bool AskBreach(int place) {
    if (g_off || g_drill || g_ask) return false;
    g_ask_place = place;
    const uint32_t at = now() + 2600;   // time to read the lines, and for the enter key to come up
    __atomic_store_n(&g_ask, at ? at : 1, __ATOMIC_RELEASE);
    return true;
}

// the picture breaks up in bands, then nothing for a moment. only writes: reading the frame
// buffer back is slow.
static void torn(uint32_t ms) {
    uint32_t r = (uint32_t)__builtin_ia32_rdtsc() | 1;
    const uint32_t line = g_screen.w * g_screen.bytes;
    for (uint32_t t0 = now(); now() - t0 < ms; ) {
        const uint32_t part = (now() - t0) * 256 / ms;
        for (uint32_t n = 0; n < 5 + part / 12; n++) {
            r ^= r << 13; r ^= r >> 17; r ^= r << 5;
            const uint32_t y = r % g_screen.h, h = 2 + (r >> 20) % 22, how = (r >> 12) & 7;
            for (uint32_t k = y; k < y + h && k < g_screen.h; k++) {
                uint8_t* d = (uint8_t*)g_screen.pixels + (uint64_t)k * g_screen.stride;
                if (how > 2) { uint64_t c = line; __asm__ __volatile__("rep stosb" : "+D"(d), "+c"(c) : "a"(how == 3 ? 0x18 : 0) : "memory"); continue; }
                for (uint32_t x = 0; x + 4 <= line; x += 4) {
                    r ^= r << 13; r ^= r >> 17; r ^= r << 5;
                    const uint32_t v = (r & 63) + (how == 0 ? 60 : 8);
                    *(volatile uint32_t*)(d + x) = v * 0x010101u;
                }
            }
        }
        (void)key();
        Scheduler::SleepMs(24);
    }
    for (uint32_t k = 0; k < g_screen.h; k++) {
        uint8_t* d = (uint8_t*)g_screen.pixels + (uint64_t)k * g_screen.stride; uint64_t c = line;
        __asm__ __volatile__("rep stosb" : "+D"(d), "+c"(c) : "a"(0) : "memory");
    }
    for (uint32_t t0 = now(); now() - t0 < 700; ) { (void)key(); Scheduler::SleepMs(20); }
}

bool BreachGate() {
    const uint32_t at = __atomic_load_n(&g_ask, __ATOMIC_ACQUIRE);
    if (__builtin_expect(!at, 1) || (int32_t)(now() - at) < 0) return false;
    const int was = g_force;
    if (g_ask_place >= 0) g_force = g_ask_place;
    g_drill = true;
    g_kscreen_hold = true;              // no frame of the desktop lands on this one, and the display
    IntelFlip::YieldScreen();           // shows the buffer that is drawn on here
    SerialLogger::Log("[faultscreen] drill: a break-in\r\n");
    Choice c = RESTORE;
    if (open()) {
        torn(900);
        // the same lines as a real one, with this machine's own numbers
        static char t[320]; int n = 0;
        auto put = [&](const char* q) { while (*q && n + 1 < (int)sizeof(t)) t[n++] = *q++; t[n] = 0; };
        auto num = [&](uint64_t v, uint32_t base, int width) {
            char b[24]; int k = 24; b[--k] = 0;
            do { b[--k] = "0123456789abcdef"[v % base]; v /= base; width--; } while ((v || width > 0) && k);
            put(b + k);
        };
        const DateTime d = TimeManager::NowLocalDateTime();
        const uint64_t up = Timer::GetRealMs64();
        put("Kernel memory access\nStop 0x5e\nProcess sh pid 101\nCPU "); num(SMP::CpuIndex(), 10, 1);
        put("\nAddress 0x"); num((uint64_t)(uintptr_t)&BreachGate, 16, 16);
        put("\n"); num(d.year, 10, 4); put("-"); num(d.mon, 10, 2); put("-"); num(d.dom, 10, 2);
        put(" "); num(d.h, 10, 2); put(":"); num(d.m, 10, 2); put(":"); num(d.s, 10, 2);
        put("\nUptime "); num(up / 1000, 10, 1); put(" s\nTest: hacked");
        c = Show(t, 120000);
    }
    Close();
    g_force = was;
    while (Mouse::HasEvent()) (void)Mouse::GetEvent();      // clicks into the dark
    g_kscreen_hold = false;
    Graphics::MarkFullScreenDirty();
    g_drill = false;
    __atomic_store_n(&g_ask, 0u, __ATOMIC_RELEASE);
    SerialLogger::Log("[faultscreen] drill over\r\n");
    if (c == OFF) PowerManager::Request(PowerManager::ACTION_SHUTDOWN, "drill");
    return true;
}

void Close() {
    g_player = nullptr;
    give(&g_works); give(&g_mem); give(&g_file); give(&g_back);
}
}  // namespace FaultScreen
