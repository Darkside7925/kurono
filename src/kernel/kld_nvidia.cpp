// the nvidia gpu through a KLD container: flags, start gate, power-on. see
// kld_nvidia.h and kld/NVIDIA.md.

#include "kld_nvidia.h"
#include "kld_gpu_auto.h"
#include "../drivers/timer.h"
#include "kld_broker.h"
#include "pci.h"
#include "vmm.h"
#include "../drivers/serial.h"
#include "../virt/pci_passthrough.h"
#include "../drivers/nvidia_gpu.h"
#include "../linux/dri_dev.h"
#include "../linux/gpu_env.h"
#include "../proc/scheduler.h"
#include "../system/hw_trial.h"
#include "kld_auto.h"
#include "kld_fw.h"

namespace KldNvidia {

namespace {

bool        g_wanted;
volatile bool g_ended;       // the container ran and is gone
bool        g_off;
bool        g_auto;          // started through Entry(): the driver must pass its copy test
bool        g_screen_ok;
bool        g_power = true;
bool        g_fbtest;
char g_fake_intel;        // kurono.kld.nvidia.fakeintel=s|l|q, rig: intel serves, fails after 20 s, never answers
uint64_t    g_boot_fb[8];   // every picture the firmware left, one per gop handle
int         g_boot_fb_n;
bool      (*g_power_hook)();
char        g_args[96];
const char* g_argv[8];
int         g_argc;
const char* g_status = "not looked for yet";

// value of "key=value" in the command line, up to the next space
bool get_value(const char* cmdline, const char* key, char* out, int max)
{
    int kl = 0;
    while (key[kl]) kl++;
    for (const char* p = cmdline; p && *p;) {
        while (*p == ' ' || *p == '\t') p++;
        int i = 0;
        while (i < kl && p[i] == key[i]) i++;
        if (i == kl && p[i] == '=') {
            p += kl + 1;
            int n = 0;
            while (*p && *p != ' ' && *p != '\t' && n + 1 < max) out[n++] = *p++;
            out[n] = 0;
            return true;
        }
        while (*p && *p != ' ' && *p != '\t') p++;
    }
    return false;
}

bool is_one(const char* cmdline, const char* key)
{
    char v[8];
    return get_value(cmdline, key, v, sizeof(v)) && v[0] == '1' && !v[1];
}

void say(const char* s)
{
    SerialLogger::Log("[kld-nvidia] ");
    SerialLogger::Log(s);
    SerialLogger::Log("\r\n");
}

bool find_card(uint32_t* bdf_out)
{
    int n = KldBroker::ScanDeviceCount();
    for (int i = 0; i < n; i++) {
        uint32_t bdf, ven, dev;
        if (!KldBroker::ScanDeviceAt(i, &bdf, &ven, &dev, nullptr, nullptr, nullptr)) continue;
        if (ven == VENDOR && dev == DEVICE) {
            if (bdf_out) *bdf_out = bdf;
            return true;
        }
    }
    return false;
}

// is the address inside a memory bar of this function? only config reads: a
// bar is aligned to its size, so the lowest set bit of its base bounds it. that
// is never too small, so it can only refuse more.
//
// one more bound: a live bar of another function that starts between our base
// and the address ends our bar, two live bars never overlap.
bool other_bar_between(uint32_t bdf, uint64_t base, uint64_t phys)
{
    int n = KldBroker::ScanDeviceCount();
    for (int k = 0; k < n; k++) {
        uint32_t o, ven, dev;
        if (!KldBroker::ScanDeviceAt(k, &o, &ven, &dev, nullptr, nullptr, nullptr) || o == bdf) continue;
        uint8_t b = (uint8_t)(o >> 16), d = (uint8_t)(o >> 8), f = (uint8_t)o;
        if (!(PCI::Read32(b, d, f, 0x04) & 2)) continue;   // memory decode off: not live
        int bars = (PCI::Read32(b, d, f, 0x0C) >> 16 & 0x7F) == 1 ? 2 : 6;
        for (int i = 0; i < bars; i++) {
            uint32_t lo = PCI::Read32(b, d, f, (uint8_t)(0x10 + i * 4));
            if (lo & 1) continue;
            uint64_t at = lo & ~0xFull;
            if ((lo & 6) == 4 && i < bars - 1) at |= (uint64_t)PCI::Read32(b, d, f, (uint8_t)(0x10 + ++i * 4)) << 32;
            if (at > base && at <= phys) return true;
        }
    }
    return false;
}

bool one_in_a_bar(uint32_t bdf, uint64_t phys, bool* any_bar, uint64_t* bar1)
{
    uint8_t b = (uint8_t)(bdf >> 16), d = (uint8_t)(bdf >> 8), f = (uint8_t)bdf;
    bool hit = false;
    int nth = 0;
    *any_bar = false;
    for (int i = 0; i < 6; i++) {
        uint32_t lo = PCI::Read32(b, d, f, (uint8_t)(0x10 + i * 4));
        if (lo & 1) continue;
        bool is64 = (lo & 6) == 4;
        uint64_t base = lo & ~0xFull;
        if (is64 && i < 5) base |= (uint64_t)PCI::Read32(b, d, f, (uint8_t)(0x14 + i * 4)) << 32;
        if (is64) i++;
        if (!base) continue;
        *any_bar = true;
        if (nth++ == 1 && bar1) *bar1 = base;
        uint64_t len = base & (~base + 1);
        if (phys >= base && phys - base < len && !other_bar_between(bdf, base, phys)) hit = true;
    }
    return hit;
}

bool in_a_bar(uint32_t bdf, bool* any_bar, uint64_t* bar1)
{
    bool hit = one_in_a_bar(bdf, 0, any_bar, bar1);
    for (int i = 0; i < g_boot_fb_n; i++) hit |= one_in_a_bar(bdf, g_boot_fb[i], any_bar, bar1);
    return hit;
}

// does the card send a picture to a screen right now? only reads. 1 yes, 0 no,
// -1 its registers do not tell. the armed total of each head, at the place
// nouveau's gb202_head_state reads it: no picture without a raster.
int scanning_out(uint32_t bdf)
{
    uint8_t b = (uint8_t)(bdf >> 16), d = (uint8_t)(bdf >> 8), f = (uint8_t)bdf;
    if (!(PCI::Read32(b, d, f, 0x04) & 2)) return 0;   // memory decode off: the firmware left it alone
    uint32_t lo = PCI::Read32(b, d, f, 0x10);
    uint64_t base = lo & ~0xFull;
    if ((lo & 6) == 4) base |= (uint64_t)PCI::Read32(b, d, f, 0x14) << 32;
    if ((lo & 1) || !base) return -1;
    auto rd = [&](uint32_t off) -> uint32_t {
        uint64_t p = (base + off) & ~0xFFFull;
        KernelVMM::MapPage(p, p, PTE_PRESENT | PTE_WRITABLE | PTE_PCD);
        return *(volatile uint32_t*)(uintptr_t)(base + off);
    };
    uint32_t id = rd(0);
    if (((id >> 20) & 0x1FF) != 0x1B5) return -1;
    int r = 0;
    for (int h = 0; h < 8; h++) {
        uint32_t v = rd(0x68A064 + (uint32_t)h * 0x800);
        if (v == 0xFFFFFFFFu || (v & 0xFFFF0000u) == 0xBADF0000u) { if (!r) r = -1; continue; }
        if ((v & 0xFFFF) && (v >> 16)) {
            SerialLogger::Log("[kld-nvidia] head "); SerialLogger::LogDec(h);
            SerialLogger::Log(" is lit, total "); SerialLogger::LogDec((int)(v & 0xFFFF));
            SerialLogger::Log("x"); SerialLogger::LogDec((int)(v >> 16)); SerialLogger::Log("\r\n");
            r = 1;
        }
    }
    return r;
}

}  // namespace

void BootParse(const char* boot_cmdline, bool safe_boot)
{
    if (!boot_cmdline) return;
    char v[16];
    if (get_value(boot_cmdline, "kurono.kld.nvidia.fakeintel", v, sizeof(v))) g_fake_intel = v[0];
    bool on = is_one(boot_cmdline, "kurono.kld.nvidia");
    g_screen_ok = is_one(boot_cmdline, "kurono.kld.nvidia.screen");
    g_fbtest = is_one(boot_cmdline, "kurono.kld.nvidia.fbtest");
    if (get_value(boot_cmdline, "kurono.kld.nvidia.power", v, sizeof(v)) && v[0] == '0') g_power = false;
    if (get_value(boot_cmdline, "kurono.kld.nvidia.args", g_args, sizeof(g_args))) {
        for (char* p = g_args; *p && g_argc < 8;) {
            g_argv[g_argc++] = p;
            while (*p && *p != '+') p++;
            if (*p) *p++ = 0;
        }
    }
    if (get_value(boot_cmdline, "kurono.kld.nvidia", v, sizeof(v)) && v[0] == '0') {
        g_off = true;
        g_status = "off (kurono.kld.nvidia=0)";
        return;
    }
    if (safe_boot) {
        g_off = true;
        g_status = "off: safe start";
        if (!on) return;
        say("safe start: the container is not started");
        return;
    }
    if (get_value(boot_cmdline, "kurono.vm.gpu", v, sizeof(v)) && v[0] == 'n') {
        g_off = true;
        g_status = "off: the card belongs to the linux guest (kurono.vm.gpu=nvidia)";
        say("kurono.vm.gpu=nvidia is on: the card stays with the linux guest");
        return;
    }
    if (!on) return;
    g_wanted = true;
    g_status = "waiting for the card";
}

bool Wanted() { return g_wanted; }
bool Off() { return g_off; }
void NoteBootFramebuffer(uint64_t phys)
{
    if (!phys) return;
    for (int i = 0; i < g_boot_fb_n; i++) if (g_boot_fb[i] == phys) return;
    if (g_boot_fb_n < 8) g_boot_fb[g_boot_fb_n++] = phys;
}
void SetPowerHook(bool (*fn)()) { g_power_hook = fn; }
const char* Status() { return g_status; }

void Prepare()
{
    if ((!g_wanted && !g_auto) || find_card(nullptr)) return;
    if (!g_power || !g_power_hook) {
        g_status = "no 10de:2f58 on the bus";
        say("no 10de:2f58 on the bus (power-on not tried)");
        return;
    }
    say("no 10de:2f58 on the bus: trying the acpi power-on");
    bool up = g_power_hook();
    int added = up ? KldBroker::RescanNew() : 0;
    if (!added || !find_card(nullptr)) {
        g_status = "the card did not come up (see [gpupower] in the log)";
        say("the card did not come up, the desktop goes on without it");
        return;
    }
    say("the card is on the bus now");
}

bool AllowStart(uint32_t bdf)
{
    uint8_t b = (uint8_t)(bdf >> 16), d = (uint8_t)(bdf >> 8), f = (uint8_t)bdf;
    if (PCIPassthrough::IsReserved(b, d, f)) {
        g_status = "refused: the card is reserved for a linux guest";
        say("refused: this function is reserved for a linux guest");
        return false;
    }
    bool any = false;
    uint64_t bar1 = 0;
    bool on_card = in_a_bar(bdf, &any, &bar1);
    if (!any) {
        // hybrid mode firmware leaves a card it did not use without addresses
        if (!PCIPassthrough::PlaceBars(b, d, f)) {
            g_status = "refused: the card has no memory windows";
            say("refused: the card has no memory windows and they could not be placed");
            return false;
        }
        KldBroker::RefreshBars(bdf);
        on_card = in_a_bar(bdf, &any, &bar1);
    }
    if (g_fbtest && bar1) {
        NoteBootFramebuffer(bar1 + 0x1000);
        on_card = in_a_bar(bdf, &any, &bar1);
    }
    if (on_card && !g_screen_ok) {
        g_status = "refused: this card shows the desktop (hybrid mode needed)";
        say("refused: the boot picture is in this card's memory, it shows the desktop.");
        say("switch the laptop to hybrid graphics, or kurono.kld.nvidia.screen=1 (may go black)");
        return false;
    }
    // starting the gsp takes the display engine away from the firmware's
    // picture, so a card with any lit head stays as it is.
    int lit = scanning_out(bdf);
    if (lit > 0 && !g_screen_ok) {
        g_status = "refused: a screen is connected to this card and lit";
        say("refused: this card drives a screen. starting it would turn that screen off");
        say("use the outputs of the other gpu, or kurono.kld.nvidia.screen=1 (may go black)");
        return false;
    }
    if (lit < 0 && !g_boot_fb_n && !g_screen_ok) {
        g_status = "refused: cannot tell whether this card drives a screen";
        say("refused: neither the firmware nor the card tells whether it drives a screen");
        return false;
    }
    if (lit < 0) say("the card's display registers cannot be read, going by the firmware's list of screens");
    g_status = "running";
    return true;
}

int AppendArgs(const char** av, int n, int max)
{
    if (g_auto && n < max) av[n++] = "check";      // no passed copy test, no /dev/dri
    for (int i = 0; i < g_argc && n < max; i++) av[n++] = g_argv[i];
    return n;
}

void ContainerExited(int rc)
{
    g_ended = true;
    g_status = rc == 0 ? "the driver could not start the card (see the log)" : "the driver stopped with an error (see the log)";
    say("the driver is gone; apps fall back to software drawing until the next boot");
    KldGpu::Report("nouveau", KldGpu::FAILED, g_status);
}

[[noreturn]] static void park() { for (;;) Scheduler::SleepMs(60000); }
// nothing went wrong, the card is left alone: only Settings says why
[[noreturn]] static void leave(const char* why, KldGpu::State st = KldGpu::NOT_HERE)
{
    g_status = why; say(why);
    HwTrial::NotStarted("nvidia", why);
    KldGpu::Report("nouveau", st, why);
    park();
}
[[noreturn]] static void failed(const char* why)
{
    HwTrial::Failed("nvidia", why);
    g_status = why;
    say(why);
    KldGpu::Report("nouveau", KldGpu::FAILED, why);
    park();
}

// the intel gpu goes first, this card only takes over when that one does not serve. returns
// when it is our turn; as long as intel serves it stays in here and watches. an intel start
// that never says how it ended gets 3 minutes.
static KldGpu::State intel_state(uint32_t waited)
{
    if (g_fake_intel == 's' || (g_fake_intel == 'l' && waited < 20000)) return KldGpu::SERVING;
    if (g_fake_intel == 'l') return KldGpu::FAILED;
    if (g_fake_intel == 'q') return KldGpu::STARTING;
    return KldGpu::Get("i915");
}

static void wait_for_turn()
{
    KldGpu::Choice c = KldGpu::Wanted();
    if (c == KldGpu::NVIDIA) { say("kurono.gpu=nvidia: this card goes first"); return; }
    if (c != KldGpu::AUTO) leave(c == KldGpu::OFF ? "off (kurono.gpu=off)" : "off (kurono.gpu=intel)", KldGpu::REFUSED);
    uint32_t t0 = Timer::GetRealMs();
    bool told = false;
    int down = 0;
    for (;;) {
        KldGpu::State s = intel_state(Timer::GetRealMs() - t0);
        if (s == KldGpu::SERVING) {
            down = 0;
            if (!told) {
                told = true;
                g_status = "waiting: the intel gpu draws for programs";
                say(g_status);
                HwTrial::NotStarted("nvidia", "the intel gpu draws for programs");
            }
        } else if (s == KldGpu::STARTING) {
            if (!told && Timer::GetRealMs() - t0 > 180000) { say("the intel gpu never said how its start ended, going on"); return; }
        } else if (!told || ++down > 15) {      // once it served, a restart of its container gets 30 s
            say(s == KldGpu::NOT_HERE ? "the intel gpu cannot be used here, taking over"
              : s == KldGpu::REFUSED ? "the intel gpu was left off, taking over" : "the intel gpu failed, taking over");
            HwTrial::NotStarted("nvidia", "");
            return;
        }
        Scheduler::SleepMs(told ? 2000 : 500);
    }
}

// the firmware of a hybrid laptop may leave the card without power, and then nothing on the
// bus shows it. only on the layout the power-on was written for: arrow lake-hx graphics and
// an empty root port 00:06.0. every other machine is left alone.
static bool maybe_unpowered()
{
    if (!g_power || !g_power_hook) return false;
    if (PCI::Read32(0, 2, 0, 0) != 0x7D678086u) return false;
    if ((PCI::Read32(0, 6, 0, 0) & 0xFFFF) != 0x8086 || (PCI::Read32(0, 6, 0, 0x08) >> 16) != 0x0604) return false;
    uint8_t bus = (uint8_t)(PCI::Read32(0, 6, 0, 0x18) >> 8);
    return !bus || (PCI::Read32(bus, 0, 0, 0) & 0xFFFF) == 0xFFFF;
}

bool MayServe()
{
    if (g_off || !(KldAuto::FamilyKnown("nouveau") || KldAuto::FamilyEmbedded("nouveau"))) return false;
    KldGpu::State st = KldGpu::Get("nouveau");
    if (st == KldGpu::REFUSED) return false;
    uint32_t bdf = 0;
    if (!find_card(&bdf)) return maybe_unpowered();
    if (st == KldGpu::SERVING || g_screen_ok) return true;
    // the first boot asks before Entry() has looked for screens: look once here. reads only.
    static int shows = -1;
    if (shows < 0) {
        bool any = false;
        uint64_t bar1 = 0;
        shows = in_a_bar(bdf, &any, &bar1) || (any && scanning_out(bdf) == 1) ? 1 : 0;
    }
    return shows == 0;
}

void Entry()
{
    if (g_off || g_wanted) park();
    Scheduler::SleepMs(4000);
    uint32_t bdf = 0;
    bool there = find_card(&bdf);
    if (!there && !maybe_unpowered()) leave("no nvidia gpu this driver knows");
    if (!KldAuto::ImageReady("nouveau")) leave("KLDNVID.ELF is not on the KURONO partition");
    if (!KldFw::Has("nouveau", "nvidia/gb205/gsp/gsp-570.144.bin"))
        leave("its firmware is not installed (Settings, Linux, Download)");
    // all this only reads. a card that shows a picture is nothing to warn about at every
    // boot, so it never reaches the guard.
    bool any = false;
    uint64_t bar1 = 0;
    if (there) in_a_bar(bdf, &any, &bar1);
    if (any && !AllowStart(bdf)) {
        const char* why = g_status;
        for (const char* r = "refused: "; *r && *why == *r; r++) why++;
        HwTrial::NotStarted("nvidia", why);
        KldGpu::Report("nouveau", KldGpu::REFUSED, why);
        park();
    }
    wait_for_turn();
    if (!HwTrial::MayStart("nvidia")) {
        g_status = "left off by the start guard or its switch in Settings";
        say(g_status);
        KldGpu::Report("nouveau", KldGpu::REFUSED, g_status);
        park();
    }
    g_auto = true;
    Prepare();
    if (!there && !find_card(&bdf)) failed("the card did not power on");
    if (!AllowStart(bdf)) { const char* why = g_status; failed(why); }
    // a failure here is not the end: the driver asks for the file again itself.
    KldFw::Preload("nouveau", "nvidia/gb205/gsp/gsp-570.144.bin");
    g_status = "starting";
    DriDev::g_enabled = true;
    NvidiaGPU::HandOver();      // the old driver writes no register from here on
    if (!KldAuto::StartLate("nouveau", bdf)) failed("the container could not be started");
    for (int i = 0; i < 900 && !GpuEnv::HasNvidia() && !KldAuto::LateGaveUp("nouveau") && !g_ended; i++)
        Scheduler::SleepMs(100);
    if (!GpuEnv::HasNvidia()) failed(g_ended ? "the driver could not start the card" : "the card was not ready after 90 seconds");
    Scheduler::SleepMs(5000);
    if (!GpuEnv::HasNvidia()) failed("the driver stopped right after its start");
    g_status = "running, for programs chosen with prime-run";
    say("PASS render only, prime-run programs use the nvidia gpu");
    HwTrial::Healthy("nvidia");
    KldGpu::Report("nouveau", KldGpu::SERVING, "render only");
    park();
}

}  // namespace KldNvidia

// end of file.
