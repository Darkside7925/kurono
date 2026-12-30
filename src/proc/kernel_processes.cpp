// Kurono OS - kernel process registry implementation
//
// Each kernel-mode process spawned here owns one subsystem and runs an
// infinite Sleep/Yield loop.  They are scheduled cooperatively via the
// preemptive scheduler in proc/scheduler.cpp; PIT IRQ0 charges runtime
// against the active process and sets need_resched when its timeslice
// is exhausted.

#include "../hotswap/hotswap.h"
#include "../kernel/kld_touch.h"
#include "../system/workagent.h"
#include "../ui/kcast.h"   // screen sharing modal and overlay
#include "../hyper/load.h"
#include "../system/limits.h"
#include "kernel_processes.h"
#include "stallrec.h"
#include "scheduler.h"
#include "smp.h"
#include "../hal/hal.h"   // per-cpu busy tables for [cpuload]
#include "spinlock.h"
#include "kernel_locks.h"
#include "../kernel/types.h"
#include "../kernel/heap.h"
#include "../kernel/memboot.h"   // boot ram census
#include "../kernel/hrtimer.h"
#include "../kernel/time.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../drivers/keyboard.h"
#include "../drivers/mouse.h"
#include "../drivers/audio.h"
#include "../drivers/audio_server.h"
#include "../drivers/pulse_server.h"
#include "../drivers/audio_r3.h"
#include "../drivers/ac97.h"
#include "../drivers/graphics.h"
#include "../drivers/intel_accel.h"   // hardware cursor frame accounting
#include "../kernel/kld_display.h"       // KLD display desktop bridge
#include "../drivers/display_mgr.h"
#include "../drivers/usb.h"
#include "../drivers/e1000.h"
#include "../system/fault_screen.h"
#include "../system/ui_config.h"
#include "../net/network.h"
#include "../net/dhcp.h"
#include "../net/tcpip.h"
#include "../net/sntp.h"   // network time service
#include "../linux/linux_netbridge.h"   // wake inet pollers after the nic drain
#include "../system/input_manager.h"
#include "../system/logging.h"
#include "../ui/desktop.h"
#include "../ui/theme.h"
#include "../ui/theme_tour.h"
#include "../ui/window_manager.h"
#include "../ui/drag_log.h"
#include "../ui/frame_cost.h"   // kurono.gui.rest
#include "../ui/ws_overview.h"   // overview fade keeps the loop rendering
#include "../ui/kcast_picker.h"
#include "../ui/ui_diag.h"   // kurono.uidiag=1 pointer/drag counters
#include "../ui/wayland_server.h"   // route scroll to the surface under the pointer
#include "../ui/gui_lock.h"         // the compositor state lock: the render vs the writers
#include "../drivers/outputs.h"   // OUTPUT_MAX for the soft relayout reloc arrays
#include "../ui/gui.h"   // GUI::UpdateBackbuffer for the resolution-change relayout
#include "../ui/perf_hud.h"
#include "../ui/boot_anim.h"
#include "../ui/frame_pacer.h"   // sub-ms frame period + adaptive refresh step
#include "../system/setup_screen.h"
#include "../ui/lockscreen.h"
#include "../system/screen_power.h"
#include "../system/power.h"   // Ending test
#include "../ui/camera_prompt.h"
#include "../system/hw_trial.h"   // note the first painted desktop for the trial guard
#include "../system/freezerec.h"   // freeze recorder GUI hook
#include "../system/user_mgmt.h"
#include "../apps/terminal.h"
#include "../shell/shell.h"   // KuronoShell::Execute for detached desktop launches
#include "../kernel/userspace.h"   // sched=2 ctrl+c cancel probe for the launcher wait
#include "../linux/kpty.h"            // the exec bridge writes a built-in's text to its pair
#include "../linux/linux_syscall.h"   // sched=2: kernel-proc work runs under the syscall-layer lock
#include "../linux/ls_internal.h"     // helpers for the ls_boot_flag and ls_kls_global revert flags
#include "../apps/task_manager.h"
#include "../apps/system_settings.h"   // @settings gui autorun sentinel
#include "../apps/settings.h"
#include "../system/display_change.h"
#include "../apps/settings_display.h"   // displays page overlay hook
#include "../ui/control_center.h"
#include "../ui/kss.h"
#include "../ui/notification.h"
#include "../apps/kj.h"   // kj-scripted animation demo (kurono.kjdemo)
#include "../apps/media_player.h"
#include "../apps/denji_app.h"
#include "../security/ksa.h"   // one-shot interactive prompt demo (kurono.ksa.prompt)
#include "../kernel/taskmem.h"   // kurono.taskmem=1 app scopes
#include "../ui/gfx_bench.h"     // kurono.gfxstats / kurono.gfxbench frame stats
#include "../ui/gfx_trace.h"     // kurono.gfxtrace per-frame record ring
#include "../ui/gfx_oracle.h"    // kurono.gfx.oracle damage oracle
// linux layer boot flags (linux_syscall.cpp, declared at global scope in
// src/linux/ls_internal.h): the kernel procs' revert flags read them directly.
bool ls_boot_flag(const char* token);   // exact boot-cmdline token
bool ls_kls_global();                   // kurono.kls=global
// input ring diagnostics (system/input_manager.cpp): [0] events dropped, [1] key-downs
// queued. the input kproc's poll gate uses [1] as a key-down activity tick.
extern volatile uint32_t g_imdbg[4];
// test rig globals, defined in hal/hal.cpp
extern volatile uint32_t g_ffcrash_secs;
extern volatile uint64_t g_ffcrash_as, g_ffcrash_at;
extern volatile int g_ffreopen_left;
int g_gui_extra_terms = 0;   // kurono.guiterms=N: extra terminal windows after the autorun one
uint32_t g_gui_ff_after_s = 0;   // kurono.ffafter=N: firefox N s after the autorun command
static int g_wp_test = 0;    // kurono.wptest=1: deterministic wallpaper damage test

// these are the revert-flag helpers, defined in src/linux/linux_syscall.cpp.
bool ls_boot_flag(const char* token);
bool ls_kls_global();

bool     g_ksa_prompt_demo_lock  = false;   // test: ask while a lock is pending
uint64_t g_ksa_prompt_demo_at_ms = 0;       // test: fire at this boot time

namespace KernelProcesses {

namespace {
// graphics-loop heartbeat: GUIProcessEntry stamps this with Timer::GetRealMs()
// every iteration; the watchdog process treats a >3 s gap as a stalled display
// and attempts a backend reinit. volatile because it is written by the gui
// process and read by the watchdog process.
volatile uint32_t g_last_frame_ms = 0;
constexpr int  GUI_AUTORUN_MAX = 256;
char           g_gui_autorun_cmd[GUI_AUTORUN_MAX] = {};
volatile bool  g_gui_autorun_armed = false;
// one-shot interactive ksa prompt demo (kurono.ksa.prompt). armed early; the
// gui process fires it once after the desktop has presented some frames so the
// modal lands over a real desktop.
volatile bool  g_ksa_prompt_demo_armed = false;
volatile bool  g_ksa_prompt_demo_cred  = false;
// one-shot kj-scripted animation demo (kurono.kjdemo). armed early; the gui
// process runs a shipped .kj script once after the desktop is up, so a real
// on-screen animation (an eased accent transition) is driven through the kj host
// bindings rather than c++.
volatile bool  g_kj_demo_armed = false;
// detached shell command slot: written by desktop launchers on the gui
// process, drained by the shell process below - no terminal window involved.
// single slot on purpose: the shell process runs one command at a time, and a
// second desktop launch while one is in flight should be refused, not queued
// behind a possibly minutes-long install.
constexpr int  DETACHED_CMD_MAX = 256;
char           g_detached_cmd[DETACHED_CMD_MAX] = {};
volatile bool  g_detached_armed   = false;
volatile bool  g_detached_running = false;
// gui frame pacing: the next frame deadline on the FramePacer ns clock, and
// whether the previous loop iteration rendered (an idle gap breaks the
// streak, so the first frame after it is neither late nor a miss).
uint64_t       g_pace_due_ns = 0;
uint64_t       g_pace_last_start_ns = 0;
bool           g_pace_streak = false;
bool           g_pace_gap = false;      // the loop had nothing to draw for less than two frames
}

void ArmKsaPromptDemo(bool want_cred) {
    g_ksa_prompt_demo_cred  = want_cred;
    g_ksa_prompt_demo_armed = true;
}

// test hook (kurono.ksa.endtest=1): after a while turn the screen off the way a
// closed lid does, queue a restart, and ask a prompt like the power worker does
// when a save failed. Ending() must end the screen wait, not leave it stuck.
void KsaEndingTestEntry() {
    Scheduler::SleepMs(30000);
    if (ScreenPower::IsOff()) { }
    ScreenPower::RequestOff("test", false);
    for (int i = 0; i < 250 && !ScreenPower::IsOff(); i++) Scheduler::SleepMs(20);
    PowerManager::Request(PowerManager::ACTION_RESTART, "test");
    KSARequest req;
    req.title = "Ending Test";
    req.detail = "ending prompt";
    req.command = req.detail;
    req.category = KSA_CAT_SETTINGS;
    req.username = "root";
    req.want_cred = false;
    req.deny_default = true;
    KSAVerdict v;
    KSA::Prompt(req, v);
    for (;;) Scheduler::SleepMs(60000);
}

void ArmKjDemo() { g_kj_demo_armed = true; }

void SetWpTest(int mode) { g_wp_test = mode; }

// deterministic wallpaper damage test. two plain windows with a static pattern
// are moved, minimized, restored and closed on a fixed ms schedule so a
// headless harness can compare screendumps with kurono.wpdamage on and off.
// window content never animates (no app, no clock), so the frames must match
// pixel for pixel outside the taskbar clock.
namespace {
int g_wp_test_id_a = -1, g_wp_test_id_b = -1;
int g_wp_test_stage = -1;
uint32_t g_wp_test_t0 = 0;

void wp_test_render(Window* win, int x, int y, int w, int h) {
    bool odd = win && win->title[0] == 'B';
    Graphics::FillRect(x, y, w, h, odd ? 0xFF2A2038u : 0xFF202A38u);
    for (int yy = 0; yy < h; yy += 40) {
        for (int xx = 0; xx < w; xx += 40) {
            bool checker = (((xx / 40) + (yy / 40) + (odd ? 1 : 0)) & 1) != 0;
            Graphics::FillRect(x + xx + 4, y + yy + 4, 28, 28,
                               checker ? 0xFFE8E8E8u : 0xFF485878u);
        }
    }
    Graphics::FillRect(x + 12, y + h - 34, w - 24, 10, odd ? 0xFFE08040u : 0xFF40C080u);
}

void wp_test_step(int step) {
    SerialLogger::Log("[wptest] step=");
    SerialLogger::LogDec(step);
    SerialLogger::Log("\r\n");
}

void wp_test_tick() {
    if (!g_wp_test) return;
    if (BootAnim::CoversScreen()) return;
    uint32_t now = Timer::GetRealMs();
    if (g_wp_test_stage < 0) {
        g_wp_test_stage = 0;
        g_wp_test_t0 = now + 800;
        return;
    }
    if ((int32_t)(now - g_wp_test_t0) < 0) return;
    switch (g_wp_test_stage) {
    case 0:
        g_wp_test_id_a = WindowManager::CreateWindow("A", 140, 150, 420, 300, wp_test_render, nullptr);
        g_wp_test_id_b = WindowManager::CreateWindow("B", 620, 320, 360, 260, wp_test_render, nullptr);
        g_wp_test_t0 = now + 2200;
        g_wp_test_stage = 1;
        wp_test_step(1);
        break;
    case 1:
        WindowManager::MoveWindow(g_wp_test_id_a, 500, 170);
        g_wp_test_t0 = now + 2200;
        g_wp_test_stage = 2;
        wp_test_step(2);
        break;
    case 2:
        WindowManager::Minimize(g_wp_test_id_a);
        g_wp_test_t0 = now + 2200;
        g_wp_test_stage = 3;
        wp_test_step(3);
        break;
    case 3:
        WindowManager::Unminimize(g_wp_test_id_a);
        g_wp_test_t0 = now + 2200;
        g_wp_test_stage = 4;
        wp_test_step(4);
        break;
    case 4:
        WindowManager::CloseWindow(g_wp_test_id_b);
        g_wp_test_t0 = now + 2200;
        g_wp_test_stage = 5;
        wp_test_step(5);
        break;
    case 5:
        WindowManager::MoveWindow(g_wp_test_id_a, 140, 150);
        g_wp_test_t0 = now + 2200;
        g_wp_test_stage = 6;
        wp_test_step(6);
        break;
    case 6:
        g_wp_test_stage = 7;
        wp_test_step(7);
        break;
    default:
        break;
    }
}
}

uint32_t LastGuiFrameMs() { return g_last_frame_ms; }
void GuiIsHere() { g_last_frame_ms = Timer::GetRealMs(); }   // drawing something else

// sched=2: desktop launches get their own launcher kernel procs instead of
// queueing behind whatever the shell is running (a terminal's claude used to
// block the firefox icon, and firefox blocked every terminal). each launcher
// owns one slot; RunProcessWithArgs inside it waits cooperatively.
constexpr int  LAUNCH_SLOTS = 6;
char           g_launch_cmd[LAUNCH_SLOTS][DETACHED_CMD_MAX] = {};
volatile int   g_launch_state[LAUNCH_SLOTS] = {};   // 0 free, 1 armed, 2 running
int            g_launch_pair[LAUNCH_SLOTS] = { -1, -1, -1, -1, -1, -1 };   // bridge: the terminal pair, -1 none
void*          g_launch_kproc[LAUNCH_SLOTS] = {};
volatile int   g_launch_cancel[LAUNCH_SLOTS] = {};

static bool launch_slot_arm(const char* cmd) {
    // the same command already armed or running in another launcher: refuse,
    // so the desktop shows "already starting" instead of a second instance.
    for (int s = 0; s < LAUNCH_SLOTS; s++) {
        if (__atomic_load_n(&g_launch_state[s], __ATOMIC_ACQUIRE) == 0) continue;
        int i = 0;
        while (cmd[i] && g_launch_cmd[s][i] == cmd[i]) i++;
        if (cmd[i] == 0 && g_launch_cmd[s][i] == 0) return false;
    }
    for (int s = 0; s < LAUNCH_SLOTS; s++) {
        int expected = 0;
        if (!__atomic_compare_exchange_n(&g_launch_state[s], &expected, 3, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) continue;
        int i = 0;
        while (cmd[i] && i < DETACHED_CMD_MAX - 1) { g_launch_cmd[s][i] = cmd[i]; i++; }
        g_launch_cmd[s][i] = 0;
        __atomic_store_n(&g_launch_state[s], 1, __ATOMIC_RELEASE);
        return true;
    }
    return false;   // every launcher busy
}

// sched=2: terminal worker kernel procs - each runs one terminal window's
// command (TerminalApp::WorkerTick), so a long command in one window does not
// block the others. same stack budget as the shell.
template <int S>
[[noreturn]] static void TermWorkerEntry() {
    while (true) {
        TerminalApp::WorkerTick(S);
        Scheduler::SleepMs(40);   // 4 workers: ~100 idle wakeups/s on the bsp
    }
}

template <int S>
[[noreturn]] static void LauncherProcessEntry() {
    while (true) {
        g_launch_kproc[S] = (void*)Scheduler::GetCurrentProcess();
        if (__atomic_load_n(&g_launch_state[S], __ATOMIC_ACQUIRE) == 1) {
            __atomic_store_n(&g_launch_state[S], 2, __ATOMIC_RELEASE);
            LinuxSyscall::SetBridgeTty(g_launch_pair[S]);
            SerialLogger::Log("[launcher] ");
            SerialLogger::Log(g_launch_cmd[S]);
            SerialLogger::Log("\r\n");
            static char lout[LAUNCH_SLOTS][2048];
            lout[S][0] = 0;
            KuronoShell::Execute(g_launch_cmd[S], lout[S], (int)sizeof(lout[S]));
            if (lout[S][0]) {
                SerialLogger::Log("[launcher] output: ");
                SerialLogger::Log(lout[S]);
                SerialLogger::Log("\r\n");
                // a bridged built-in's returned text goes to its terminal
                if (g_launch_pair[S] >= 0) {
                    int ll = 0; while (lout[S][ll]) ll++;
                    Kpty::SlaveWrite(g_launch_pair[S], (const uint8_t*)lout[S], ll);
                    if (ll > 0 && lout[S][ll - 1] != '\n') Kpty::SlaveWrite(g_launch_pair[S], (const uint8_t*)"\n", 1);
                }
            }
            LinuxSyscall::SetBridgeTty(-1);
            g_launch_pair[S] = -1;
            g_launch_cancel[S] = 0;
            __atomic_store_n(&g_launch_state[S], 0, __ATOMIC_RELEASE);
        }
        Scheduler::SleepMs(25);
    }
}

int RunShellCommandBridge(const char* cmd, int pair) {
    if (!cmd || !cmd[0] || !Scheduler::DetachedLaunch()) return -1;
    for (int s = 0; s < LAUNCH_SLOTS; s++) {
        int expected = 0;
        if (!__atomic_compare_exchange_n(&g_launch_state[s], &expected, 3, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) continue;
        int i = 0;
        while (cmd[i] && i < DETACHED_CMD_MAX - 1) { g_launch_cmd[s][i] = cmd[i]; i++; }
        g_launch_cmd[s][i] = 0;
        g_launch_pair[s] = pair;
        g_launch_cancel[s] = 0;
        __atomic_store_n(&g_launch_state[s], 1, __ATOMIC_RELEASE);
        return s;
    }
    return -1;
}
bool BridgeBusy(int pair) {
    for (int s = 0; s < LAUNCH_SLOTS; s++)
        if (g_launch_pair[s] == pair && __atomic_load_n(&g_launch_state[s], __ATOMIC_ACQUIRE) != 0) return true;
    return false;
}
void BridgeCancel(int pair) {
    for (int s = 0; s < LAUNCH_SLOTS; s++)
        if (g_launch_pair[s] == pair && __atomic_load_n(&g_launch_state[s], __ATOMIC_ACQUIRE) != 0) g_launch_cancel[s] = 1;
}
bool BridgeCancelRequested() {
    void* me = (void*)Scheduler::GetCurrentProcess();
    for (int s = 0; s < LAUNCH_SLOTS; s++)
        if (g_launch_kproc[s] == me && g_launch_pair[s] >= 0 && g_launch_cancel[s]) return true;
    return false;
}

bool RunShellCommandDetached(const char* cmd) {
    if (!cmd || !cmd[0]) return false;
    if (Scheduler::DetachedLaunch()) return launch_slot_arm(cmd);
    if (g_detached_armed || g_detached_running) return false;
    int i = 0;
    while (cmd[i] && i < DETACHED_CMD_MAX - 1) {
        g_detached_cmd[i] = cmd[i];
        i++;
    }
    g_detached_cmd[i] = 0;
    g_detached_armed = true;
    return true;
}

// on the second scheduler mode, user programs run on application processors while
// kernel processes run on the boot processor. their shared state is serialized by the
// big lock, so a kernel process holds it while working. a diagnostic logs phases.
struct GuiHoldProbe {
    static constexpr int PH_MAX = 24;
    struct Row { const char* name; uint64_t held_ns; uint64_t max_ns; uint32_t n; };
    const bool* held; const uint32_t* gen; uint32_t t; uint64_t t_ns; const char* name; bool was_held; uint32_t g0;
    Row rows[PH_MAX]; int nrows; uint32_t rep_ms;
    GuiHoldProbe(const bool* h, const uint32_t* g)
        : held(h), gen(g), t(Timer::GetRealMs()),
          t_ns(LinuxSyscall::KlsProfOn() ? FramePacer::NowNs() : 0), name("top"),
          was_held(*h), g0(*g), nrows(0), rep_ms(0) {}
    // a phase is a span between two phase() marks; the name is set by the mark
    // that starts it.
    int row(const char* n) {
        for (int i = 0; i < nrows; i++) if (rows[i].name == n) return i;
        if (nrows >= PH_MAX) return 0;
        Row& r = rows[nrows]; r.name = n; r.held_ns = 0; r.max_ns = 0; r.n = 0;
        return nrows++;
    }
    // loop top: close the previous iteration's last phase and print the 10 s
    // window, then re-anchor.
    void begin() {
        uint32_t now = Timer::GetRealMs();
        if (LinuxSyscall::KlsProfOn()) { report(now); t_ns = FramePacer::NowNs(); }
        t = now; name = "top"; was_held = *held; g0 = *gen;
    }
    void phase(const char* next) {
        uint32_t now = Timer::GetRealMs();
        // the ns clock costs two 64-bit divides: profile mode only.
        bool prof = LinuxSyscall::KlsProfOn();
        uint64_t now_ns = prof ? FramePacer::NowNs() : 0;
        static uint32_t s_logs = 0;
        if (now - t >= 50 && was_held && *held && *gen == g0 && s_logs < 200 && LinuxSyscall::KlsProfOn()) {   // held the whole span; kurono.klsprof=1
            s_logs++;
            SerialLogger::Log("[guihold] "); SerialLogger::Log(name);
            SerialLogger::Log(" ms="); SerialLogger::LogDec((int)(now - t));
            SerialLogger::Log(" t="); SerialLogger::LogDec((int)now);
            SerialLogger::Log("\r\n");
        }
        // [guiph]: per-phase kls hold time, so the sections the gui loop takes
        // can be checked against the [klsp99] kproc line. a phase counts as
        // held only when kls was held for the whole span.
        if (LinuxSyscall::KlsProfOn()) {
            int i = row(name);
            rows[i].n++;
            if (was_held && *held && *gen == g0) {
                uint64_t d = now_ns - t_ns;
                rows[i].held_ns += d;
                if (d > rows[i].max_ns) rows[i].max_ns = d;
            }
        }
        t = now; t_ns = now_ns; name = next; was_held = *held; g0 = *gen;
    }
    void report(uint32_t now) {
        if (!rep_ms) { rep_ms = now ? now : 1; return; }
        if ((uint32_t)(now - rep_ms) < 10000u) return;
        rep_ms = now;
        uint64_t tot = 0;
        for (int i = 0; i < nrows; i++) tot += rows[i].held_ns;
        SerialLogger::Log("[guiph] hold_ms="); SerialLogger::LogDec((int)(tot / 1000000ull));
        for (int i = 0; i < nrows; i++) {
            if (!rows[i].n) continue;
            SerialLogger::Log(" "); SerialLogger::Log(rows[i].name);
            SerialLogger::Log(":"); SerialLogger::LogDec((int)rows[i].n);
            SerialLogger::Log(":"); SerialLogger::LogDec((int)(rows[i].held_ns / 1000000ull));
            SerialLogger::Log(":"); SerialLogger::LogDec((int)(rows[i].max_ns / 1000ull));
            rows[i].held_ns = 0; rows[i].max_ns = 0; rows[i].n = 0;
        }
        SerialLogger::Log("\r\n");
    }
};

extern "C" bool kls_busy_elsewhere();   // linux_syscall.cpp
struct KlsSection {
    bool held = false;
    // an option (kurono.kls.guibody) to hold the gui lock instead of the big lock around
    // the gui loop body, with the same enter and leave plumbing. the body does not block,
    // so sleeping happens between sections. a setup frame still needs the big lock.
    bool gui_used = false;   // hold gui not kls when entered (set per iteration)
    bool kls_held = false;   // true only for a real kls hold: the [guiph] probe's
                             // input, so a gui hold reads as 0 kls hold there
    uint32_t gen = 0;   // enters so far: the [guihold] probe skips a phase that re-took kls
    uint64_t wait_ns = 0;   // time spent waiting in enter(), kept out of the frame's cost
    void enter() {
        if (held) return;
        struct Timed { uint64_t& w; uint64_t a; ~Timed() { w += FramePacer::NowNs() - a; } } timed{wait_ns, FramePacer::NowNs()};
        // cpu 0's processes share it: one waiting for the big lock in kls_lock stood
        // there with all of them behind it (75 to 200 ms). sleep while it is taken, for a
        // while: after that wait with the lock's own priority, so it cannot starve.
        if (!gui_used || !gui_lock_enabled())
            for (int i = 0; i < 20 && kls_busy_elsewhere(); i++) Scheduler::SleepMs(1);
        // gui_used already implies gui_lock_enabled() (guibody_uses_gui gates on
        // it); the second test only keeps the fallback correct if that ever
        // changes - a reverted gui split means the old whole-section design,
        // which needs kls, not "hold nothing".
        if (gui_used && gui_lock_enabled()) {
            gui_lock();
            held = true; kls_held = false; gen++;
            return;
        }
        if (Scheduler::SchedV2()) {
            uint32_t w0 = Timer::GetRealMs();
            LinuxSyscall::LayerLock(); held = true; kls_held = true; gen++;
            uint32_t w = Timer::GetRealMs() - w0;
            static uint32_t s_wait_logs = 0;
            if (w >= 50 && s_wait_logs < 100 && LinuxSyscall::KlsProfOn()) {   // waiting for kls, not holding it; kurono.klsprof=1
                s_wait_logs++;
                SerialLogger::Log("[guihold] kls-wait ms="); SerialLogger::LogDec((int)w);
                SerialLogger::Log(" t="); SerialLogger::LogDec((int)Timer::GetRealMs()); SerialLogger::Log("\r\n");
            }
        }
    }
    void leave() {
        if (!held) return;
        // release the lock enter() actually took: kls_held says it, so the
        // gui/reverted-guibody fallthrough in enter() cannot leak kls here.
        //
        if (kls_held) LinuxSyscall::LayerUnlock();
        else          gui_unlock();
        held = false; kls_held = false;
    }
    ~KlsSection() { leave(); }
};

// kurono.kls.kpsched=global: the scheduler heartbeat and logging kprocs keep the whole loop
//   kls section. kurono.kls=global covers it as well.
static bool kpsched_needs_kls() {
    static int s = -1;
    if (s < 0) s = (ls_kls_global() || ls_boot_flag("kurono.kls.kpsched=global")) ? 1 : 0;
    return s == 1;
}

// kurono.kls.reap=global: the heartbeat's reap trio (deferred drain, ReapTick,
// FinishIrqKills) keeps its old kls section; the tick/sleep-queue stay off kls.
// the reaps take proc_lock and the reap-ring locks themselves now.
static bool reap_needs_kls() {
    static int s = -1;
    // the off-kls status/frame writes need the mm locks live: with mmap/fault
    // reverted their mm_lock_as returns false and nothing would serialize
    // them against the destroys, so stay on kls then
    if (s < 0) s = (ls_kls_global() || ls_boot_flag("kurono.kls.reap=global") || !lsx::mm_locks_on()) ? 1 : 0;
    return s == 1;
}

// kurono.kls.kpgui=global keeps the gui loop's big-lock section whole. by default the
// device polls run before it, touching only driver state under the input lock, and the
// section is still taken once per frame.
static inline bool kpgui_whole() {
    static int s = -1;
    if (s < 0) s = (ls_boot_flag("kurono.kls.kpgui=global") || ls_kls_global()) ? 1 : 0;
    return s != 0;
}

// kurono.kls.guibody=global keeps the frame body under the big lock. by default it
// holds the gui lock instead, like the render block, and writers take that lock under
// the big lock. if the render split is off there is no gui lock, so it stays on it.
static inline bool guibody_uses_gui() {
    static int s = -1;
    if (s < 0) {
        bool revert = ls_kls_global() || ls_boot_flag("kurono.kls.guibody=global");
        s = (!revert && gui_lock_enabled()) ? 1 : 0;
    }
    return s != 0;
}

// kurono.inputprof=1: split the gui's input phase - the [fstall] in= column - into
// the g_input_lock wait, each device poll, the wm input handoff and the task-manager
// census, and log any part over 1.5 ms. diagnostic only, never in a default boot.
//
static bool g_input_prof = false;
static void input_prof_init() {
    static int s = -1;
    if (s < 0) s = ls_boot_flag("kurono.inputprof=1") ? 1 : 0;
    g_input_prof = s != 0;
}
static inline uint64_t iprof_us() { return FramePacer::NowNs() / 1000ull; }
static uint32_t g_iprof_pid = 0;   // the gui task, for the hal busy sampler
static inline uint32_t iprof_busy() { return g_iprof_pid ? (uint32_t)hal_pid_busy_ms(g_iprof_pid) : 0; }
static void iprof_logb(const char* what, uint64_t d, uint32_t bms) {
    if (!g_input_prof || d < 1500) return;
    static uint32_t s_nb = 0;
    if (s_nb >= 4000) return;
    s_nb++;
    SerialLogger::Log("[inprof] "); SerialLogger::Log(what);
    SerialLogger::Log(" us="); SerialLogger::LogDec((int)d);
    SerialLogger::Log(" busy="); SerialLogger::LogDec((int)bms);
    SerialLogger::Log(" t="); SerialLogger::LogDec((int)Timer::GetRealMs());
    SerialLogger::Log("\r\n");
}
static void iprof_log(const char* what, uint64_t d) {
    if (!g_input_prof) return;
    // the whole-loop spans are noisy and kls-dominated; the parts matter.
    static const char* coarse[] = { "preupd", "kls-wait", "late-kls-wait", "late-total" };
    uint64_t lim = 1500;
    for (unsigned ci = 0; ci < sizeof(coarse) / sizeof(coarse[0]); ci++) {
        const char* a = what; const char* b = coarse[ci];
        while (*a && *a == *b) { a++; b++; }
        if (*a == 0 && *b == 0) { lim = 4000; break; }
    }
    if (d < lim) return;
    static uint32_t s_n = 0;
    if (s_n >= 4000) return;
    s_n++;
    SerialLogger::Log("[inprof] "); SerialLogger::Log(what);
    SerialLogger::Log(" us="); SerialLogger::LogDec((int)d);
    SerialLogger::Log(" t="); SerialLogger::LogDec((int)Timer::GetRealMs());
    SerialLogger::Log("\r\n");
}

// the gui's device poll: keyboard/mouse/usb share g_input_lock with the input
// process and PumpUI, so no path reenters the 8042/backdoor mid-transaction.
// no kls: the polls touch only driver state and the event rings (the input
// kproc has run exactly this outside kls since the stage 3 split).
static void gui_poll_devices(bool late = false) {
    if (!g_input_prof) {
        SpinLockCpuGuard guard(g_input_lock);
        Keyboard::Poll();
        Mouse::Poll();
        USB::PollHID();   // inputprocess starves here for usb devices too
        return;
    }
    uint64_t a = iprof_us(); uint32_t ba = iprof_busy();
    SpinLockCpuGuard guard(g_input_lock);
    uint64_t b = iprof_us(); uint32_t bb = iprof_busy();
    Keyboard::Poll();
    uint64_t c = iprof_us(); uint32_t bc = iprof_busy();
    Mouse::Poll();
    uint64_t d = iprof_us(); uint32_t bd = iprof_busy();
    USB::PollHID();
    uint64_t e = iprof_us(); uint32_t be = iprof_busy();
    const char* pfx = late ? "late-" : "";
    char key[16];
    const char* names[4] = { "lock", "keyboard", "mouse", "usb" };
    uint64_t durs[4] = { b - a, c - b, d - c, e - d };
    uint32_t bd_[4] = { bb - ba, bc - bb, bd - bc, be - bd };
    for (int i = 0; i < 4; i++) {
        int n = 0; const char* q = pfx; while (*q && n < 15) key[n++] = *q++;
        const char* r = names[i]; while (*r && n < 15) key[n++] = *r++;
        key[n] = 0;
        iprof_logb(key, durs[i], bd_[i]);
    }
}

// kurono.input.latepoll=1 (off): the input half of the gui iteration runs right
// after the pacer's deadline wait instead of before the damage gate, so the
// sample is as close to the render as possible.
static bool g_input_late = false;
void SetInputLatePoll(bool on) { g_input_late = on; }

// the pointer sample, the event drain and the wm and desktop input handoff, as one body.
// returns true when it dirtied anything. the cursor position last fed here is file static, so
// the late poll gate can see whether a pointer sample is still pending.
static int g_in_last_mx = -1, g_in_last_my = -1;   // where the pointer was drawn
// the drawn position: between two reports of a slow pointer (Mouse::DrawPos).
// a drag or a window animation follows the true position, so nothing trails the
// cursor or keeps a copy of it.
static void gui_pointer_pos(int* x, int* y) {
    *x = Mouse::mx;
    *y = Mouse::my;
    if (WindowManager::IsDragging() || WindowManager::HasActiveAnimations()) return;
    Mouse::DrawPos(FramePacer::NowNs(), FramePacer::PeriodNs(), x, y);
}
// UTC us of the input sample this frame took (0 = nothing sampled): the [ftrace]
// lat_in_us reports present minus this, i.e. how long the sampled pointer/event
// waited before it reached the screen.
static uint64_t g_in_sample_us = 0;
// whether input is pending for the damage gate. a button edge also counts when it did
// not come through the event ring, because a synthetic press set straight on the
// mouse would otherwise wait and land on the wrong spot.
static bool gui_input_pending() {
    return Mouse::mx != g_in_last_mx || Mouse::my != g_in_last_my ||
           Mouse::HasEvent() || Mouse::HasButtonEdge() || Keyboard::HasChar() || Mouse::HasFinger();
}
static bool gui_apply_input(bool ftrace, GuiHoldProbe& gh) {
    bool touched = false;
    g_in_sample_us = 0;
    // Track cursor movement: any pointer motion marks the UI dirty so the
    // cursor stays responsive even on an otherwise static screen. when the
    // intel hardware cursor plane takes the move (kurono.igpu.accel=1) no
    // frame is needed at all; hover/button/scroll still mark dirty below.
    //
    gh.phase("mouse");
    int px, py;
    gui_pointer_pos(&px, &py);
    if (px != g_in_last_mx || py != g_in_last_my) {
        g_in_sample_us = TimeManager::NowUTC().us;
        if (!IntelAccel::CursorUpdate(px, py)) {
            Graphics::MarkUIDirty();
            touched = true;
            // software cursor: damage the old and the new footprint before the frame renders, so the
            // wallpaper and windows repaint under the arrow at both places. The damage gated present does
            // not re-blit the whole wallpaper to erase the old one.
            if (g_in_last_mx >= 0) Mouse::DamageCursor(g_in_last_mx, g_in_last_my);
            Mouse::DamageCursor(px, py);
        }
        g_in_last_mx = px;
        g_in_last_my = py;
    }

    // while the ksa modal is up, the devices (usb included) still feed the
    // same rings, but the modal consumes them instead of the desktop. the
    // desktop keeps compositing underneath us and stays live.
    bool modal = KSA::ModalActive();
    if ((modal || SetupScreen::Active()) && Mouse::HasFinger()) {
        // these two read whole notches from the mouse ring
        static int s_part;
        bool end = false;
        s_part += Mouse::TakeFinger(&end);
        Mouse::PushWheel(s_part / 120);
        s_part = end ? 0 : s_part % 120;
    }
    if (modal) {
        KSA::PumpPromptInput();
        Graphics::MarkUIDirty();   // hover/typed echo/cursor move this frame
        touched = true;
    } else if (KCast::PickerActive()) {
        while (Mouse::HasEvent()) Mouse::GetEvent();
        KCast::HandlePointer(Mouse::mx, Mouse::my, Mouse::IsLeftDown(), Mouse::LeftClicked());
        while (Keyboard::HasChar()) Keyboard::GetChar();
        Graphics::MarkUIDirty();
        touched = true;
    } else if (SetupScreen::Active()) {
        // the setup covers the desktop and takes the input
        SetupScreen::PumpInput();   // marks the ui dirty itself on real input
    } else {
        // Drain mouse events.
        int scroll_delta = 0;
        while (Mouse::HasEvent()) {
            Mouse::Event mevt = Mouse::GetEvent();
            g_in_sample_us = TimeManager::NowUTC().us;
            Graphics::MarkUIDirty();             // any button/scroll changes state
            touched = true;
            if (mevt.type == 3) { scroll_delta += mevt.dz; continue; }
            if (mevt.type == 1 || mevt.type == 2) {
                WindowManager::HandlePointerButton(mevt.x, mevt.y,
                    (int)mevt.button, mevt.type == 1);
            }
        }

        bool mouse_clicked = Mouse::LeftClicked();
        bool mouse_down = Mouse::IsLeftDown();
        if (mouse_clicked || mouse_down) { Graphics::MarkUIDirty(); touched = true; }
        char kb_char = 0;
        if (Keyboard::HasChar()) { kb_char = Keyboard::GetChar(); Graphics::MarkUIDirty(); touched = true; }
        DesktopEnvironment::HandleInput(Mouse::mx, Mouse::my,
                                        mouse_down, mouse_clicked, kb_char);
        while (Keyboard::HasChar()) {
            kb_char = Keyboard::GetChar();
            Graphics::MarkUIDirty();
            touched = true;
            // pass the real held button state. the input handler detects edges to report press and
            // release, so a synthetic false fired a release mid-hold and the next frame fired a
            // press, turning one click into a double click.
            DesktopEnvironment::HandleInput(Mouse::mx, Mouse::my, Mouse::IsLeftDown(), false, kb_char);
        }

        if (Mouse::HasFinger()) {
            Graphics::MarkUIDirty();
            touched = true;
            int notches = WaylandServer::PumpFinger(Mouse::mx, Mouse::my);
            Window* fw = notches ? WindowManager::GetFocusedWindow() : nullptr;
            if (fw && fw->input && !WaylandServer::IsWaylandWindow(fw->id)) {
                { TaskMem::WindowScope _tms(fw->id); fw->input(fw, 3, notches, 0); }
            }
        }
        if (scroll_delta != 0) {
            Graphics::MarkUIDirty();
            touched = true;
            // scroll goes to the surface under the pointer (see the matching
            // note in KuronoShell::PumpUI).
            WaylandServer::ForwardWheelSteps(Mouse::mx, Mouse::my, scroll_delta);   // flips to the wl axis sign
            Window* fw = WindowManager::GetFocusedWindow();
            if (fw && fw->input && !WaylandServer::IsWaylandWindow(fw->id)) {
                { TaskMem::WindowScope _tms(fw->id); fw->input(fw, 3, scroll_delta, 0); }
            }
        }
    }
    return touched;
}

// kurono.cpuload=N: seconds between [cpuload] lines under sched=2 (30, 0 = off).
static uint32_t g_cpuload_secs = 30;
void SetCpuLoadSecs(uint32_t s) { g_cpuload_secs = s; }
// kurono.sertest=panic|hang|alone: 8 s after the desktop is up its cpu logs 400 lines at once,
// then it panics, or stops with interrupts off, or spins while no other cpu sends log bytes.
// the lines have to be on the wire and in KURONO.LOG all the same. a test, it ends the boot.
static int g_sertest = 0;
void SetSerTest(int mode) { g_sertest = mode; }
static void sertest_tick() {
    static uint32_t t0 = 0;
    const uint32_t now = Timer::GetRealMs();
    if (!t0) t0 = now;
    if (now - t0 < 8000u) return;
    if (g_sertest == 3) SerialLogger::TestOthersStuck(true);
    for (int i = 1; i <= 400; i++) { SerialLogger::Log("[sertest] line "); SerialLogger::LogDec(i); SerialLogger::Log(" of 400, some text so that it is long\r\n"); }
    if (g_sertest == 1) __asm__ __volatile__("ud2");
    if (g_sertest == 2) for (;;) __asm__ __volatile__("cli; pause");
    for (;;) __asm__ __volatile__("pause");
}

// sched=2: concurrent terminal commands (kurono.schedterm=0 keeps the single shell).
static bool g_term_workers = true;
void SetTermWorkers(bool on) { g_term_workers = on; }
// kurono.termtest=1 (test rig): 8 s after the autorun, open a second terminal
// and run `help` there while the first window's command is still running.
static bool g_term_test = false;
void SetTermTest(bool on) { g_term_test = on; }

// kurono.appexit=SECS (test rig): close firefox after SECS and census 5 s later.
static uint32_t g_appexit_secs = 0;
void SetAppExitTest(uint32_t secs) {
    g_appexit_secs = secs;
    SerialLogger::Log("[appexit] armed secs=");
    SerialLogger::LogDec((int)secs);
    SerialLogger::Log("\r\n");
}

static void appexit_entry() {
    SerialLogger::Log("[appexit] waiting for firefox\r\n");
    {
        uint64_t t0 = Timer::GetRealMs64(), i0 = Scheduler::NowMs();
        Scheduler::SleepMs(g_appexit_secs * 1000u);
        SerialLogger::Log("[appexit] woke tsc_dt_ms=");
        SerialLogger::LogDec((int)(Timer::GetRealMs64() - t0));
        SerialLogger::Log(" irq_dt_ms=");
        SerialLogger::LogDec((int)(Scheduler::NowMs() - i0));
        SerialLogger::Log("\r\n");
    }
    uint32_t pid = 0;
    for (int tries = 0; tries < 30 && !pid; tries++) {
        for (int i = 0; i < LINUX_MAX_PROCS; i++) {
            LinuxProcess* lp = LinuxSyscall::GetProcess(i);
            Process* p = lp ? lp->task : nullptr;
            if (!p || p->is_thread()) continue;
            const char* n = lp->name;   // the linux record keeps the app name (p->name is gmain)
            if (n[0]=='f'&&n[1]=='i'&&n[2]=='r'&&n[3]=='e'&&n[4]=='f'&&n[5]=='o'&&n[6]=='x'&&n[7]==0) {
                pid = p->pid; break;
            }
        }
        if (!pid) { SerialLogger::Log("[appexit] scan: no firefox yet\r\n"); Scheduler::SleepMs(1000); }
    }
    if (pid) {
        int kr = Scheduler::KillProcessGroupAsync(pid, nullptr);
        SerialLogger::Log("[appexit] end firefox group pid=");
        SerialLogger::LogDec((int)pid);
        SerialLogger::Log(" rc=");
        SerialLogger::LogDec(kr);
        SerialLogger::Log("\r\n");
    } else {
        SerialLogger::Log("[appexit] no firefox process found\r\n");
    }
    Scheduler::SleepMs(6000);
    MemBoot::Report(nullptr, 0, true);
    for (;;) Scheduler::SleepMs(60000);
}

// kurono.kstacktest=1 (test rig): a kernel proc that recurses until it runs off
// its stack, to prove the guard page faults and names the proc.
__attribute__((noinline)) static uint64_t kst_recurse(uint64_t d) {
    volatile uint8_t pad[512];
    pad[0] = (uint8_t)d;
    if (d > 1000000) return pad[0];
    return kst_recurse(d + 1) + pad[0];
}
[[noreturn]] static void KstackTestEntry() {
    Scheduler::SleepMs(4000);
    SerialLogger::Log("[kstacktest] recursing until the guard page\r\n");
    volatile uint64_t r = kst_recurse(0);
    (void)r;
    for (;;) Scheduler::SleepMs(60000);
}
static bool g_kstack_test = false;
void SetKstackTest(bool on) { g_kstack_test = on; }

// autorun grace in ms; overridden by kurono.fastrun=1 before SpawnAll().
static uint32_t g_autorun_delay_ms = 2000u;
void SetAutorunDelayMs(uint32_t ms) { g_autorun_delay_ms = ms; }

// kurono.fpsbench=1 runs a forced-render benchmark, which pegs a core on purpose. mode
// 1 renders with no pacing, while mode 2 keeps the 60 fps pacer and measures the realistic case.
static int g_fps_bench = 0;
void SetFpsBench(int mode) { g_fps_bench = mode; }
// kurono.pacesleep=1 (4e, off by default): while a frame waits for its pace
// deadline, sleep through all but the last 2 ms instead of yield-spinning the
// whole gap on the gui cpu.
static bool g_pace_sleep = false;
void SetPaceSleep(bool on) { g_pace_sleep = on; }
// kurono.pace.spin=1 (off): spin the last slice of the deadline wait on the
// tsc instead of yielding (see the wait loop).
static bool g_pace_spin = false;
void SetPaceSpin(bool on) { g_pace_spin = on; }
// kurono.gui.lazytm=1 (off): no task-manager process walk in the frame path
// while its window is closed (see the 5 s refresh block).
static bool g_gui_lazytm = false;
void SetGuiLazyTaskMgr(bool on) { g_gui_lazytm = on; }
static uint32_t g_pace_test_secs = 0;   // kurono.pacetest rig, 0 = off
static bool g_pace_test_started = false;
static uint32_t g_pace_test_until = 0;
static bool g_pace_test_on = false;
void SetPaceTest(uint32_t secs) { g_pace_test_secs = secs; }

void SetGuiAutorun(const char* cmd) {
    if (!cmd) {
        g_gui_autorun_cmd[0] = 0;
        g_gui_autorun_armed = false;
        return;
    }
    int i = 0;
    while (cmd[i] && i < GUI_AUTORUN_MAX - 1) {
        g_gui_autorun_cmd[i] = cmd[i];
        i++;
    }
    g_gui_autorun_cmd[i] = 0;
    g_gui_autorun_armed = (g_gui_autorun_cmd[0] != 0);
}

const char* GuiAutorun() { return g_gui_autorun_cmd; }

// Network process: TCP/IP polling and E1000 ownership.
//
//   `g_net_lock` protects the socket table and the ARP cache against concurrent writes from
//   packet rx and from the rest of the kernel. This loop uses a 1 ms sleep.
//   The calls below each own their state: g_net_lock for the drain, dhcp's g_tick_lock, wifi's
//   g_wifi_lock, and KVFS's g_vfs_lock for the resolv refresh. The bridge socket table is the
//   lock-free observation path that the elided poll, read and write syscalls already use.
//   The timekeeper and the kld ticker drive the same calls with no kls.
[[noreturn]] static void NetworkProcessEntry() {
    SerialLogger::Log("[NetworkProcess] online\r\n");
    static int s_net_kls_old = -1;
    if (s_net_kls_old < 0)
        s_net_kls_old = (ls_kls_global() || ls_boot_flag("kurono.kls.kpnet=global")) ? 1 : 0;
    while (true) {
        const bool old_kls = (s_net_kls_old != 0);
        KlsSection ks;
        if (old_kls) ks.enter();   // kurono.kls.kpnet=global: the old whole-body section
        {
            SpinLockCpuGuard guard(g_net_lock);
            if (TCPStack::IsUp()) {
                TCPStack::Tick();
            } else if (E1000::IsDetected()) {
                E1000::Poll();
            }
        }
        // hands the drained rx to any parked poller at once. This runs outside the net lock, because
        // the wake takes the pollreg lock and the two must not nest.
        LinuxNetBridge::WakeRxPollers();
        if (old_kls) {
            Network::RefreshLink();   // pick up a late link-up/down on the real nic
            Dhcp::Tick();             // lease acquisition, restarts itself on every link-up
        } else {
            // the link handler and the dhcp state machine run under g_net_lock,
            // the same narrower lock KldNet::Tick takes, so the two tickers can
            // never interleave them. order stays net -> dhcp's g_tick_lock.
            SpinLockCpuGuard guard(g_net_lock);
            Network::RefreshLink();   // pick up a late link-up/down on the real nic
            Dhcp::Tick();             // lease acquisition, restarts itself on every link-up
        }
        KldBroker::LineTick();
        WiFi::Tick();             // auto-rejoin a lost wifi association
        // mirror a fresh lease into the linux bridge + /etc/resolv.conf. do it
        // after the net lock and kls are released: it may write kvfs.
        LinuxNetBridge::RefreshFromKernel();
        ks.leave();
        // every ms while tcp data moves, else the card is only looked at 100 times a second
        Scheduler::SleepMs(TCPStack::Busy() ? 1 : 10);
    }
}

// Input process: keyboard / mouse / input manager polling
// kurono.input.trylock=0: the input process waits and then spins for kls on the
// gui's cpu, as before.
static bool g_input_trylock = true;
void SetInputTryLock(bool on) { g_input_trylock = on; }
static bool g_input_wake = true;   // kurono.input.wake
static Process* g_gui_task = nullptr;
static Process* g_input_task = nullptr;
static volatile uint8_t g_gui_poke = 0, g_input_poke = 0;   // an event came while awake
void SetInputWake(bool on) { g_input_wake = on; }
void InputPoke() {
    if (!g_input_wake || !Scheduler::SchedV2()) return;
    g_gui_poke = 1;
    g_input_poke = 1;
    Scheduler::PokeSleeper(g_gui_task);
    Scheduler::PokeSleeper(g_input_task);
}
// a gui loop with nothing to draw slept to the next millisecond and a commit did not wake it, and the frame after such
// a sleep started a new 4.17 ms grid: an app that answered a little late got a picture every 5 or 6 ms.
static bool g_commit_poke = true, g_early_cb = true, g_keep_grid = true;
void SetFrameTiming(bool poke, bool early, bool grid) { g_commit_poke = poke; g_early_cb = early; g_keep_grid = grid; }
void FramePoke() {
    if (!g_commit_poke || !Scheduler::SchedV2()) return;
    g_gui_poke = 1;
    Scheduler::PokeSleeper(g_gui_task);
}
static bool g_svc_yield = true;   // kurono.svc.yield
void SetSvcYield(bool on) { g_svc_yield = on; }
bool SvcYield() { return g_svc_yield; }
void SvcResched() { if (g_svc_yield) Scheduler::CondResched(); }
void SvcNap(uint32_t ms) {
    if (g_svc_yield && Scheduler::SchedV2()) { Scheduler::SleepMs(ms); return; }
    const uint32_t t0 = Timer::GetTicks();
    while ((uint32_t)(Timer::GetTicks() - t0) < ms) __asm__ __volatile__("pause");
}
static bool g_input_kls_whole = false;   // kurono.inputkls=1
void SetInputKlsWhole(bool on) { g_input_kls_whole = on; }
// the poll section still needs the big lock to route keys, but it need not be entered
// on every idle tick. it now runs on a key edge, while a key is held, when a key was
// queued, and for periodic housekeeping. kurono.kls.kpinput=global reverts.
static bool g_input_kls_gate_off = false;   // kurono.kls.kpinput=global / kurono.kls=global
static bool g_input_kls_gate_seen = false;
static bool InputKlsGateOff() {
    if (!g_input_kls_gate_seen) {
        g_input_kls_gate_seen = true;
        g_input_kls_gate_off = ls_kls_global() || ls_boot_flag("kurono.kls.kpinput=global");
    }
    return g_input_kls_gate_off;
}
static void InputKeyMask(uint64_t out[2]) {
    out[0] = out[1] = 0;
    for (int k = 1; k <= (int)KEY_WLAN; k++)   // KEY_WLAN = 114: two words
        if (Keyboard::IsKeyDown((Key)k)) out[k >> 6] |= 1ull << (k & 63);
}
[[noreturn]] static void InputProcessEntry() {
    SerialLogger::Log("[InputProcess] online\r\n");
    g_input_task = Scheduler::GetCurrentProcess();
    while (true) {
        g_input_poke = 0;
        // ksa owns input while an authorization modal is up: do not poll the
        // 8042 and feed the compositor behind the prompt's back.
        if (KSA::SecureDesktopActive()) { Scheduler::SleepMs(10); continue; }
        if (g_input_kls_whole) {   // kurono.inputkls=1: the old shape
            KlsSection ks; ks.enter();   // sched=2
            {
                SpinLockCpuGuard guard(g_input_lock);
                Keyboard::Poll();
                Mouse::Poll();
                USB::PollHID();   // poll usb hid interrupt-in endpoints
                InputManager::Poll();
            }
            ks.leave();
            Scheduler::SleepMs(8);
            continue;
        }
        // the device polls touch only driver state and event rings under the input lock, and no
        // syscall reads them. only the input poll needs the big lock, and the input lock is
        // dropped before taking it.
        {
            SpinLockCpuGuard guard(g_input_lock);
            Keyboard::Poll();
            Mouse::Poll();
            USB::PollHID();   // poll usb hid interrupt-in endpoints
        }
        // the poll section runs only when there is input to route or a periodic housekeeping tick is
        // due. A key down counter catches a press and release between samples. Single cpu mode keeps
        // the usual path.
        static bool s_pending = false;   // input waiting for a busy lock (below)
        bool poll_now = true;
        if (Scheduler::SchedV2() && !InputKlsGateOff()) {
            static uint64_t s_kb_mask[2] = {0, 0};
            static uint32_t s_kd_seen = 0;
            static uint32_t s_hk_ms = 0;
            uint64_t mask[2];
            InputKeyMask(mask);
            uint32_t kd = __atomic_load_n(&g_imdbg[1], __ATOMIC_RELAXED);
            uint32_t now_ms = Timer::GetRealMs();
            bool housekeeping = (uint32_t)(now_ms - s_hk_ms) >= 100u;
            poll_now = housekeeping || (mask[0] | mask[1]) != 0 ||
                       mask[0] != s_kb_mask[0] || mask[1] != s_kb_mask[1] || kd != s_kd_seen;
            if (poll_now) {
                s_hk_ms = now_ms; s_kb_mask[0] = mask[0]; s_kb_mask[1] = mask[1]; s_kd_seen = kd;
            }
        }
        if (s_pending) poll_now = true;   // the gate already saw that input
        if (poll_now) {
            // when the lock is busy, keep the events queued, give the cpu back and try again in 1 ms.
            // The gui shares this cpu, and a spin here would stop it for as long as the holder runs, which
            // once took 2 s. After 200 tries in a row, wait for the lock the blocking way, so a long run of
            // short holds cannot starve the keys forever.
            static uint32_t s_busy = 0;
            if (g_input_trylock && Scheduler::SchedV2() && s_busy < 200u) {
                if (LinuxSyscall::LayerTryLock()) {
                    s_busy = 0; s_pending = false;
                    { SpinLockCpuGuard guard(g_input_lock); InputManager::Poll(); }
                    LinuxSyscall::LayerUnlock();
                } else {
                    s_busy++; s_pending = true;
                    Scheduler::SleepMs(1);
                    continue;
                }
            } else {
                s_busy = 0; s_pending = false;
                KlsSection ks; ks.enter();   // sched=2
                SpinLockCpuGuard guard(g_input_lock);
                InputManager::Poll();
            }
        }
        if (!g_input_poke) Scheduler::SleepMs(8);   // 125Hz: ample for human input, 8x fewer 8042/backdoor VM-exits
    }
}

// the audio pump must run again before the mixer's dma backlog drains. holding the big
// lock for the whole loop let long waits cause dropouts, so the pump runs without it.
// pacing and usb drain stay under the lock in a second process. kurono.audiosplit=0 reverts.
static bool g_audio_kls_pump = false;
void SetAudioKlsPump(bool on) { g_audio_kls_pump = on; }

// pump cadence, one line every 10 s while a stream plays: pumps run, the longest gap
// between two, and the longest wait for kls in the pacing step.
static volatile uint32_t g_audio_kls_wait_max = 0;
static void AudioPumpReport(uint32_t now) {
    static uint32_t s_t0 = 0;
    if (!s_t0) { s_t0 = now; return; }
    if ((uint32_t)(now - s_t0) < 10000u) return;
    static uint64_t s_frames = 0;
    const uint64_t fr = AudioServer::FramesSubmitted();
    const uint32_t hz = (uint32_t)((fr - s_frames) * 1000u / (now - s_t0));   // what the card takes: 48000, or the machine under us is wrong
    s_frames = fr;
    s_t0 = now;
    uint32_t calls = 0, gap = 0;
    AudioServer::PumpStats(&calls, &gap);
    if (!calls) return;   // nothing played in this window
    uint32_t kw = g_audio_kls_wait_max; g_audio_kls_wait_max = 0;
    SerialLogger::Log("[audiopump] 10s: pumps="); SerialLogger::LogDec((int)calls);
    SerialLogger::Log(" max_gap_ms="); SerialLogger::LogDec((int)gap);
    SerialLogger::Log(" pace_kls_wait_max_ms="); SerialLogger::LogDec((int)kw);
    if (AudioBackend* be = AudioServer::ActiveBackend()) {
        static uint32_t s_dry = 0, s_dry_ms = 0;
        uint32_t d = 0, dms = 0;
        be->DryStats(&d, &dms);
        SerialLogger::Log(" card_dry="); SerialLogger::LogDec((int)(d - s_dry));
        SerialLogger::Log("/"); SerialLogger::LogDec((int)(dms - s_dry_ms)); SerialLogger::Log("ms");
        s_dry = d; s_dry_ms = dms;
        SerialLogger::Log(" target_ms="); SerialLogger::LogDec((int)(AudioServer::TargetFrames() / 48));
    }
    SerialLogger::Log(" hz="); SerialLogger::LogDec((int)hz);
    SerialLogger::Log(g_audio_kls_pump ? " mode=kls\r\n" : " mode=nokls\r\n");
}

// kurono.kls.kpaudio=global: the old whole-section shape for both audio loops
// (also implied by kurono.kls=global). read once.
static bool AudioKlsGlobal() {
    static int s_global = -1;
    if (s_global < 0)
        s_global = (ls_kls_global() || ls_boot_flag("kurono.kls.kpaudio=global")) ? 1 : 0;
    return s_global != 0;
}

// the usb audio drain and the pulse pacing are separate sections. The drain needs only the
// input lock, while pacing needs the big lock for the pulse client table.
// kurono.audiotest.pacelate=MS makes pacing late for a test.
static uint32_t g_pace_late_test_ms = 0;
void SetPaceLateTest(uint32_t ms) { g_pace_late_test_ms = ms; }

static void AudioPaceStep() {
    if (g_pace_late_test_ms) {
        static uint32_t last;
        uint32_t now = Timer::GetRealMs();
        if (now - last >= 5000u) { last = now; Scheduler::SleepMs(g_pace_late_test_ms); }
    }
    const bool whole = AudioKlsGlobal();
    if (!whole) {
        // usb audio completions and feedback are drained by the input poll. under heavy gui
        // load that process starves, so this process re-arms the feedback ring and notices
        // endpoint errors, sharing the input lock.
        SpinLockCpuGuard guard(g_input_lock);
        USB::PollHID();
    }
    uint32_t w0 = Timer::GetRealMs();
    KlsSection ks; ks.enter();   // sched=2: pulse injects into client sockets
    uint32_t w = Timer::GetRealMs() - w0;
    if (w > g_audio_kls_wait_max) g_audio_kls_wait_max = w;
    if (whole) {
        // kurono.kls.kpaudio=global: the drain was inside the same section.
        SpinLockCpuGuard guard(g_input_lock);
        USB::PollHID();
    }
    // pace pulse clients AFTER the pump: send REQUEST for the bytes the
    // mixer just consumed so firefox keeps streaming (process context
    // only - it injects into client sockets).
    if (R3Audio::Enabled()) R3Audio::Tick();
    else {
        PulseServer::Housekeep();
        if (!PulseServer::FastPace() || g_audio_kls_pump) PulseServer::Pace();
    }
    ks.leave();
}

[[noreturn]] static void AudioProcessEntry() {
    SerialLogger::Log("[AudioProcess] online\r\n");
    while (true) {
        if (g_audio_kls_pump) {
            if (AudioKlsGlobal()) {
                // the old shape: the whole loop under one kls hold.
                uint32_t w0 = Timer::GetRealMs();
                KlsSection ks; ks.enter();
                uint32_t w = Timer::GetRealMs() - w0;
                if (w > g_audio_kls_wait_max) g_audio_kls_wait_max = w;
                AudioServer::LockedTick();
                {
                    SpinLockCpuGuard guard(g_input_lock);
                    USB::PollHID();
                }
                if (R3Audio::Enabled()) R3Audio::Tick(); else { PulseServer::Housekeep(); PulseServer::Pace(); }
                ks.leave();
                AudioPumpReport(Timer::GetRealMs());
                Scheduler::SleepMs(10);
                continue;
            }
            // the pump owns the audio pump lock and the usb drain owns the input
            // lock, so neither needs kls (the split mode below already runs the
            // pump this way and the input proc runs the drain this way). kls now
            // covers only the pace call: the pulse client table and the daemon
            // stream id are still serialized by kls against client syscalls.
            AudioServer::LockedTick();
            {
                SpinLockCpuGuard guard(g_input_lock);
                USB::PollHID();
            }
            uint32_t w0 = Timer::GetRealMs();
            KlsSection ks; ks.enter();
            uint32_t w = Timer::GetRealMs() - w0;
            if (w > g_audio_kls_wait_max) g_audio_kls_wait_max = w;
            if (R3Audio::Enabled()) R3Audio::Tick(); else { PulseServer::Housekeep(); PulseServer::Pace(); }
            ks.leave();
            AudioPumpReport(Timer::GetRealMs());
            Scheduler::SleepMs(10);
            continue;
        }
        // LockedTick owns the audio pump lock (shared with the syscall-context
        // stream writers) and nothing else.
        AudioServer::LockedTick();
        // the clients are asked for more right behind the pump, on its cpu and without the
        // big kernel lock: that wait was up to 240 ms on the laptop.
        if (PulseServer::FastPace() && !R3Audio::Enabled()) PulseServer::Pace();
        AudioPumpReport(Timer::GetRealMs());
        Scheduler::SleepMs(5);
    }
}

[[noreturn]] static void AudioPaceEntry() {
    SerialLogger::Log("[AudioPace] online\r\n");
    while (true) {
        AudioPaceStep();
        Scheduler::SleepMs(10);
    }
}

// the timekeeper process keeps the wallclock as its own service (REALTIME). TimeManager::AdvanceByMs
// is also called from the gui loop, from PumpUI at every syscall and from each blocking wait. Editing
// any of those could stall the clock that ping, dns and timeouts read.
[[noreturn]] static void TimekeeperProcessEntry() {
    SerialLogger::Log("[TimekeeperProcess] online\r\n");
    while (true) {
        uint32_t e = Timer::ElapsedSinceLast();
        if (e > 0) TimeManager::AdvanceByMs(e);
        {
            static uint32_t s_rtc_ms = 0;
            uint32_t rnow = Timer::GetRealMs();
            if (rnow - s_rtc_ms >= 10000u) { s_rtc_ms = rnow; TimeManager::WatchRTC(); }
        }
        // network service lives here as well as in the network process: the
        // realtime clock keeper never starves, and an idle desktop can sleep its
        // gui loop for minutes. 10ms matches the network process cadence.
        {
            static uint32_t s_net_ms = 0;
            uint32_t nnow = Timer::GetTicks();
            if ((uint32_t)(nnow - s_net_ms) >= 10u) {
                s_net_ms = nnow;
                if (TCPStack::IsUp()) {
                    SpinLockCpuGuard guard(g_net_lock);
                    TCPStack::Tick();
                } else if (E1000::IsDetected()) {
                    SpinLockCpuGuard guard(g_net_lock);
                    E1000::Poll();
                }
                Dhcp::Tick();
                LinuxNetBridge::RefreshFromKernel();
            }
        }
        // timerfd expiries: wake parked pollers so a poll on a timerfd is woken by
        // the expiry, not by the 2-16 tick restart backstop. no-op with none due.
        //
        LinuxSyscall::TimerfdTick();
        StallRec::Flush();
        Scheduler::SleepMs(5);   // 200hz clock service; the irq keeps sub-ms ticks
    }
}

// Scheduler process: HRTimer + sleep-queue service (REALTIME)
//
//   The IRQ0 hook already calls HRTimer::Tick + wake_due_processes
//   on every PIT pulse; this process is mostly a defensive heartbeat
//   that runs at REALTIME priority so an orphaned sleeper still wakes
//   if the IRQ path is disabled briefly.
[[noreturn]] static void SchedulerProcessEntry() {
    SerialLogger::Log("[SchedulerProcess] online\r\n");
    const bool kls_whole = kpsched_needs_kls();
    const bool reap_kls = reap_needs_kls();
    while (true) {
        KlsSection ks;
        if (kls_whole) {
            ks.enter();
            HRTimer::Tick();
            Hyper::Beat();   // a sign of life for the hypervisor, once a second
            // the steps are independent, so drop kls and take a voluntary preemption point between
            // them; kls is never held across the yield. this keeps the heartbeat from holding the
            // bsp for a long window during the /proc refresh.
            ks.leave(); Scheduler::CondResched(); ks.enter();
            Scheduler::ServiceSleepQueue();
        } else {
            // HRTimer::Tick fires the /proc refresh, which only writes KVFS (g_vfs_lock +
            // heap), and wake_due_processes already runs from IRQ0 under an IrqGuard: neither
            // needs kls. kls is not held across the yield between them.
            HRTimer::Tick();
            Hyper::Beat();   // a sign of life for the hypervisor, once a second
            Scheduler::CondResched();
            Scheduler::ServiceSleepQueue();
            // the reaps below take proc_lock and the reap-ring locks themselves (slot
            // claims, the wait4/exit handshake, AS destroy under mm, free-later); the
            // elided exit/wait4 paths already run the same teardown without kls.
            if (reap_kls) ks.enter();   // kurono.kls.reap=global: keep the old kls hold
        }
        Scheduler::DrainDeferredReaps();
        if (kls_whole || reap_kls) {
            ks.leave(); Scheduler::CondResched(); ks.enter();
            LinuxSyscall::ReapTick();   // sched=2: exited threads/zombies -> real reap
            LinuxSyscall::FinishIrqKills();   // sched=2: records of async fatal kills
            ks.leave();
        } else {
            Scheduler::CondResched();
            LinuxSyscall::ReapTick();   // sched=2: exited threads/zombies -> real reap
            LinuxSyscall::FinishIrqKills();   // sched=2: records of async fatal kills
        }
        Scheduler::CondResched();
        Limits::Tick();   // tables near their limit
        Scheduler::KstackCensus();   // guarded kernel stacks: high-water marks
        Scheduler::KprocLatReport();  // kurono.kplat=1
        Scheduler::WakeLatReport();   // kurono.wakelat=1: wake-to-run block every 10 s
        // per-cpu load + service cpus: one [cpuload] line every 30 s under sched=2
        // (kurono.cpuload=N: every N s, 0 = off), percent busy of each cpu since
        // the last line, from the per-cpu busy side tables in hal.cpp. the [svc]
        // line follows it while service cpus are in use.
        if (Scheduler::SchedV2() && g_cpuload_secs) {
            static uint64_t s_cl_ms = 0;
            static uint64_t s_cl_busy[HAL_CPU_SLOTS], s_cl_tot[HAL_CPU_SLOTS];
            uint64_t nw = Timer::GetRealMs64();
            if (s_cl_ms == 0) s_cl_ms = nw;
            if (nw - s_cl_ms >= (uint64_t)g_cpuload_secs * 1000u) {
                s_cl_ms = nw;
                char line[400]; int lp = 0;
                auto put = [&](const char* t) { while (*t && lp < (int)sizeof(line) - 1) line[lp++] = *t++; };
                auto num = [&](uint64_t v) { char b[24]; int k = 0; do { b[k++] = (char)('0' + v % 10); v /= 10; } while (v && k < 23); while (k && lp < (int)sizeof(line) - 1) line[lp++] = b[--k]; };
                put("[cpuload]");
                uint32_t ncpu = SMP::CpuCount(); if (ncpu > (uint32_t)HAL_CPU_SLOTS) ncpu = HAL_CPU_SLOTS;
                uint32_t over50 = 0;
                for (uint32_t c = 0; c < ncpu; c++) {
                    uint64_t b = g_cpu_busy_ticks[c], t = g_cpu_total_ms[c];
                    uint64_t db = b - s_cl_busy[c], dt = t - s_cl_tot[c];
                    s_cl_busy[c] = b; s_cl_tot[c] = t;
                    uint64_t pct = dt ? (db * 100u) / dt : 0;
                    if (pct > 100) pct = 100;
                    if (pct >= 50) over50++;
                    put(" c"); num(c); put("="); num(pct);
                }
                put(" busy50="); num(over50);
                line[lp] = 0;
                SerialLogger::Log(line); SerialLogger::Log("\r\n");
                if (Scheduler::UiCpu() || Scheduler::VmCpu()) {
                    char sv[300]; Scheduler::ServiceCensus(sv, (int)sizeof(sv));
                    SerialLogger::Log("[svc] "); SerialLogger::Log(sv); SerialLogger::Log("\r\n");
                    Hyper::LogCounts("so far");   // nothing without kurono.hyper=1
                }
            }
        }
        if (Scheduler::SchedV2()) {
            // one census line whenever it moved, at most every 10 s.
            static uint64_t s_last_fr = ~0ull, s_last_ms = 0;
            uint64_t fr = 0, lk = 0; int pe = 0;
            Scheduler::ReapStats(&fr, &pe, &lk);
            uint64_t nw = Timer::GetRealMs64();
            if (fr != s_last_fr && nw - s_last_ms >= 10000) {
                s_last_fr = fr; s_last_ms = nw;
                uint32_t tm = 0, tg = 0;
                lsx::proc_thread_counts(&tm, &tg);
                if (tm || tg) {
                    SerialLogger::Log("[threads] since the last line made="); SerialLogger::LogDec((int)tm);
                    SerialLogger::Log(" ended="); SerialLogger::LogDec((int)tg);
                    SerialLogger::Log("\r\n");
                }
                SerialLogger::Log("[reap] freed="); SerialLogger::LogDec((int)fr);
                SerialLogger::Log(" pending="); SerialLogger::LogDec(pe);
                SerialLogger::Log(" leaked="); SerialLogger::LogDec((int)lk);
                SerialLogger::Log(" heap_kb="); SerialLogger::LogDec((int)(KernelHeap::GetUsed() / 1024));
                SerialLogger::Log("\r\n");
            }
        }
        // 50ms: IRQ0 already calls wake_due_processes() every tick, so this is a
        // backup heartbeat. 1ms was 1000 redundant wakeups/sec that kept the cpu
        // from idling (HLT) - the main VMware host-CPU burn.
        Scheduler::SleepMs(50);
    }
}

// Logging process: periodic RuntimeLog flush
//
//   Walks the buffered log lines and flushes them to KVFS every 500ms.
//   RuntimeLog::MirrorSerial does the heavy lifting; this loop is
//   purely about pacing.
[[noreturn]] static void LoggingProcessEntry() {
    SerialLogger::Log("[LoggingProcess] online\r\n");
    const bool kls_whole = kpsched_needs_kls();
    while (true) {
        // move the staged serial-mirror ring into kvfs. this is the ONLY place
        // the mirror touches kvfs/heap - MirrorSerial itself just stages into
        // a static ring from whatever context it runs in.
        {
            KlsSection ks;
            if (kls_whole) ks.enter();   // kls_whole keeps the kls hold for the whole loop.
            SpinLockCpuGuard guard(g_log_lock);
            // stages under the leaf log guard, then writes KVFS under g_vfs_lock:
            // kls was only standing in for those two locks.
            RuntimeLog::FlushSerialMirror();
        }
        KernelHeap::RefillReserve();   // outside kls: grow the heap here, not inside a syscall
        GfxTrace::Dump();              // kurono.gfxtrace: serial summaries, never in the frame path
        Scheduler::SleepMs(500);
    }
}

// shell process: runs the command that TerminalApp queued. `TerminalApp::Tick()` calls
// KuronoShell::Execute when a command is pending. Doing that on this process keeps a long command such
// as `kpkg sync` or `ping 8.8.8.8` from freezing the desktop. The gui keeps drawing while the command
// runs.
[[noreturn]] static void ShellProcessEntry() {
    SerialLogger::Log("[ShellProcess] online\r\n");
    // sched=2: a program this proc launched is killed by ctrl+c in the terminal
    // (the launcher wait polls the shell's cancel flag).
    // (the terminal workers register their own probe when they run.)
    if (!(Scheduler::DetachedLaunch() && g_term_workers))
        Userspace::SetCancelProbe(Scheduler::GetCurrentProcess(), &KuronoShell::IsCommandCancelRequested);
    while (true) {
        TerminalApp::Tick();
        // detached command (desktop launchers): same worker, no terminal.
        // output is serial-only - the desktop app owns its own feedback
        // (toast + the launched window itself).
        if (g_detached_armed) {
            g_detached_armed   = false;
            g_detached_running = true;
            SerialLogger::Log("[detached] ");
            SerialLogger::Log(g_detached_cmd);
            SerialLogger::Log("\r\n");
            static char dout[2048];
            dout[0] = 0;
            KuronoShell::Execute(g_detached_cmd, dout, (int)sizeof(dout));
            if (dout[0]) {
                SerialLogger::Log("[detached] output: ");
                SerialLogger::Log(dout);
                SerialLogger::Log("\r\n");
            }
            g_detached_running = false;
        }
        Scheduler::SleepMs(25);   // drains an almost-always-empty command queue; 2ms was 500 idle wakeups/sec
    }
}

extern "C" void ff_main_ring_dump();

namespace {
// Is anything that must keep rendering continuously currently live?
// While ANY of these holds, the damage-gated loop renders every frame so a
// missed MarkUIDirty() can never freeze an in-flight animation or video.
// Conservative by design: when unsure, return true (render).
// which source last kept the loop rendering (0 = none), for the [gui] line.
static int g_active_why = 0;
static inline bool ui_activity_active() {
    int w = 0;
    if (WindowManager::IsDragging())            w = 1;   // live drag/resize
    else if (WindowManager::HasActiveAnimations()) w = 2; // open/close/min/max
    else if (Taskbar::IsAnimating())            w = 3;   // menus/popups/cursor
    else if (Desktop::IsAnimating())            w = 4;   // icon hover-pop fade
    else if (ControlCenter::IsAnimating())      w = 5;   // panel slide+fade
    else if (KSS::Anim::Active())               w = 6;   // kss tween engine in flight
    else if (KSS::Sheet::Active())              w = 7;   // kss keyframe track playing
    else if (FrameCost::g_gui_rest ? NotificationManager::NeedsFrames() : NotificationManager::ActiveCount() > 0) w = 8; // toasts in/out (a resting one: at its end)
    else if (MediaPlayerApp::IsOpen())          w = 9;   // audio/video surface
    else if (DenjiApp::NeedsFrames())           w = 10;  // media player fades / scrubbing
    else if (BootAnim::Active())                w = 11;  // boot animation tail
    else if (LockScreen::EntryActive())         w = 12;  // the desktop rising out of the lock screen
    else if (SetupScreen::WantsFrame())         w = 13;  // the setup: its scene plays (30 fps while installing)
    else if (WsOverview::Animating())           w = 14;  // the workspace overview fading in or out
    else if (KCastPicker::Animating())          w = 15;  // the sharing picker
    // the task manager refreshes once a second from its own Render(). The 250 ms
    // fallback frame drives that, so an open task manager costs about 4 frames a second.
    g_active_why = w;
    return w != 0;
}
} // namespace

// GUI process: the original main render loop
//
//   Owns DesktopEnvironment / WindowManager / Graphics::SwapBuffers.
//   Calls Yield when ShouldRender() returns false instead of busy-
//   waiting so other processes get the CPU.  Honours the
//   `kurono.gui.run` autorun by opening Terminal once at boot and
//   queueing the command.
[[noreturn]] static void GUIProcessEntry() {
    SerialLogger::Log("[GUIProcess] online\r\n");
    WorkAgent::DesktopUp();
    KldTouch::DesktopUp();
    TaskMem::SetUiTask();   // kurono.taskmem=1: PumpUI work elsewhere is charged here
    g_gui_task = Scheduler::GetCurrentProcess();
    BootAnim::GuiTakeover();   // the boot animation tail plays over the live desktop
    // no hardware cursor plane survives the hand-off: the next pointer update
    // shows it on the pipe that is under the pointer. no-op without
    // kurono.igpu.accel=1.
    IntelAccel::CursorHideAll();

    Mouse::SetAutoDraw(false);

    uint32_t gui_pid = 0;   // gfxtrace: this task's hal busy counter
    {
        Process* self = Scheduler::GetCurrentProcess();
        if (self) gui_pid = self->pid;
    }
    uint32_t frame_counter = 0;
    uint32_t fps_counter = 0;
    uint32_t last_fps_ms = Timer::GetRealMs();
    uint32_t displayed_fps = 0;
    uint32_t last_render_ms = 0;
    uint32_t last_activity_ms = Timer::GetRealMs();   // last input/animation
    // the autorun grace is 2 s, past init without dead time. a rendered-frame gate
    // does not work: an idle dirty-driven desktop can render too few frames to ever pass
    // it.
    uint32_t autorun_target_ms = Timer::GetTicks() + g_autorun_delay_ms;

    // ks/gh live across iterations so both the [guihold]/[guiph] windows and
    // the enter counter survive a continue (every path leaves kls first).
    bool laid_out = false;
    KlsSection ks;
    GuiHoldProbe gh(&ks.kls_held, &ks.gen);   // kls_held: a gui-held body reads as 0 kls hold
    input_prof_init();   // kurono.inputprof=1: input phase breakdown
    while (true) {
        g_gui_poke = 0;   // an event from here on ends the idle sleep below early
        if (__builtin_expect(g_freezetest_mode == 3, 0)) FreezeRec::OnGuiHook();
        // a gui-hosted authorization modal keeps this loop running: the gui is
        // its compositor and input pump, so the desktop keeps rendering behind
        // the prompt and usb hid keeps being polled here. when the waiting
        // syscall self-pumps the ui (bsp ring-0), the gui stands down as
        // before so two compositors never run at once.
        if (KSA::SecureDesktopActive() && !KSA::ModalGuiHosted()) {
            Scheduler::SleepMs(10); continue;
        }
        // screen off and lock run here, before any lock is taken
        // not before the first turn has laid the desktop out: that starts the window manager over, and
        // windows opened behind the lock were gone
        if (laid_out && ScreenPower::GuiGate()) continue;
        if (FaultScreen::BreachGate()) continue;   // the command "hacked"
        // gfxtrace: a record starts at the top of the iteration, before the
        // device poll, and ends after the present. an iteration that does not
        // present is simply abandoned (the next FrameBegin resets).
        const bool ftrace = GfxTrace::On();
        if (ftrace) GfxTrace::FrameBegin(FramePacer::NowNs(), hal_pid_busy_ms(gui_pid));
        if (g_input_prof) g_iprof_pid = gui_pid;   // kurono.inputprof=1
        uint64_t ip_top = g_input_prof ? iprof_us() : 0;   // kurono.inputprof=1
        // by default the gui loop runs the device polls before its big-lock section, like the
        // input process does, and the section is still taken once. kurono.kls.kpgui=global
        // keeps them inside the section.
        const bool kpgui_split = !kpgui_whole();
        if (kpgui_split) {
            // stamp the heartbeat and start the phase window before the polls,
            // so PumpUI's "gui is live" check and the [guiph] attribution both
            // see the same frame boundary.
            g_last_frame_ms = Timer::GetRealMs();
            gh.begin();
            gh.phase("input");
            gui_poll_devices();
        }
        // the gui frame body holds the gui lock instead of the big lock, like the render
        // block. writers take the gui lock under the big lock, and the body never takes it.
        // a setup frame keeps the big lock. kurono.kls.guibody selects this.
        const bool setup_active_now = SetupScreen::Active();
        ks.gui_used = guibody_uses_gui() && !setup_active_now;
        if (ftrace) {
            uint64_t kl0 = FramePacer::NowNs();
            ks.enter();
            uint64_t klw = FramePacer::NowNs() - kl0;
            GfxTrace::NoteKlsWait(klw);   // blocked on kls
            if (g_input_prof) iprof_log("kls-wait", klw / 1000ull);
        } else {
            ks.enter();   // sched=2: left before every sleep/yield below
        }
        if (!kpgui_split) {
            gh.begin();   // [guihold]: a phase of this body that held kls >= 50 ms; [guiph]: 10 s per-phase hold
            g_last_frame_ms = Timer::GetRealMs();
        }

        // resolution sync: a display backend can settle on a different mode after layout,
        // or the user can change it. the backbuffer and layout follow the final size, and
        // a ui scale change is handled here too.
        gh.phase("res");
        uint64_t ipres = g_input_prof ? iprof_us() : 0;
        Graphics::ApplyPendingUIScale();
        Graphics::ApplyPendingOutputOp();
        KldDisplay::ApplyPendingDesktop();   // mirrors the desktop once the container reports modes
        { static int __sw = -1, __sh = -1;
          int cw = Graphics::GetWidth(), ch = Graphics::GetHeight();
          bool soft_relayout = Graphics::TakeMultiRelayout();
          if (cw != __sw || ch != __sh || soft_relayout) {
              SerialLogger::Log("[res-sync] relayout to framebuffer mode\r\n");
              // keep the pointer at the same place on the screen across a scale change
              if (__sw > 0 && __sh > 0) {
                  Mouse::mx = (int)((long long)Mouse::mx * cw / __sw);
                  Mouse::my = (int)((long long)Mouse::my * ch / __sh);
              }
              if (soft_relayout && __sw > 0) {
                  // scale / output arrangement change: keep the windows
                  int ox[OUTPUT_MAX], oy[OUTPUT_MAX], sa = -1, sb = -1;
                  bool reloc = Graphics::TakeOutputReloc(ox, oy, &sa, &sb);
                  DesktopEnvironment::Relayout(cw, ch, reloc ? ox : nullptr, reloc ? oy : nullptr, sa, sb);
              } else {
                  DesktopEnvironment::Init(cw, ch);
              }
              Graphics::MarkUIDirty();
          }
          __sw = cw; __sh = ch; laid_out = true; }
        if (g_input_prof) iprof_log("res", iprof_us() - ipres);

        // Advance system wall-clock time once per frame.
        uint32_t real_elapsed = Timer::ElapsedSinceLast();
        if (real_elapsed > 0) TimeManager::AdvanceByMs(real_elapsed);

        // a pending display action re-lays out the desktop, the back buffer and
        // the wm, so it stays in the section (it is a flag check when nothing
        // is pending).
        if (frame_counter % 8 == 0) {
            uint64_t ips = g_input_prof ? iprof_us() : 0;
            SettingsApp::PollDeferredActions();
            if (g_input_prof) iprof_log("settings", iprof_us() - ips);
        }

        // poll input devices from the gui process too. under firefox the dedicated input
        // process starved and the scroll wheel went dead, while the gui process kept running.
        // the two share the input lock. kurono.kls.kpgui=global keeps the old placement.
        if (!kpgui_split) {
            gh.phase("input");
            gui_poll_devices();
        }

        // the network process also starves under firefox. the gui process always runs, so it
        // services the nic and dhcp at a low rate and lets wifi reconnect tick, taking the
        // same net lock.
        {
            static uint32_t s_net_svc_ms = 0;
            uint32_t nnow = Timer::GetTicks();
            // sched=2: the network kernel proc runs this same service every 10 ms
            // on its own; the gui's copy waited for g_net_lock while holding kls
            // (56-190 ms holds during firefox's network traffic) for no gain. the
            // one-cpu mode keeps it.
            if (!Scheduler::SchedV2() && (uint32_t)(nnow - s_net_svc_ms) >= 100u) {
                s_net_svc_ms = nnow;
                if (TCPStack::IsUp()) {
                    SpinLockCpuGuard guard(g_net_lock);
                    TCPStack::Tick();
                } else if (E1000::IsDetected()) {
                    SpinLockCpuGuard guard(g_net_lock);
                    E1000::Poll();
                }
                LinuxNetBridge::WakeRxPollers();
                Dhcp::Tick();
                LinuxNetBridge::RefreshFromKernel();
                static uint32_t s_wifi_svc_ms = 0;
                if ((uint32_t)(nnow - s_wifi_svc_ms) >= 1000u) {
                    s_wifi_svc_ms = nnow;
                    WiFi::Tick();
                }
            }
        }

        // GfxBench/GfxOracle drive the synthetic pointer/scenario; the input
        // sample itself is gui_apply_input just below (or, with
        // kurono.input.latepoll=1, right after the deadline wait).
        { uint64_t ipb = g_input_prof ? iprof_us() : 0;
          GfxBench::Tick();   // kurono.gfxbench / shell gfxbench: synthetic pointer
          ThemeTour::Tick();
          GfxOracle::Tick();  // kurono.gfx.oracle=1: the scripted damage scenario
          if (g_sertest) sertest_tick();
          if (g_input_prof) iprof_log("bench", iprof_us() - ipb); }
        if (!g_input_late) {
            uint64_t ipa = g_input_prof ? iprof_us() : 0;
            gui_apply_input(ftrace, gh);
            if (g_input_prof) iprof_log("apply", iprof_us() - ipa);
        }

        gh.phase("autorun");
        if (g_gui_autorun_armed && (int32_t)(Timer::GetTicks() - autorun_target_ms) >= 0) {
            g_gui_autorun_armed = false;
            // sentinel "@taskmgr": open the task manager instead of the terminal
            // (headless ui-debug harness for the task manager overhaul).
            const char* cmd = g_gui_autorun_cmd;
            bool open_taskmgr = (cmd[0]=='@' && cmd[1]=='t' && cmd[2]=='a' && cmd[3]=='s' &&
                                 cmd[4]=='k' && cmd[5]=='m' && cmd[6]=='g' && cmd[7]=='r' && cmd[8]==0);
            // sentinel "@firefox": launch through the desktop's detached path
            // (no terminal window) - the same flow the desktop icon uses.
            bool open_firefox = (cmd[0]=='@' && cmd[1]=='f' && cmd[2]=='i' && cmd[3]=='r' &&
                                 cmd[4]=='e' && cmd[5]=='f' && cmd[6]=='o' && cmd[7]=='x' && cmd[8]==0);
            // sentinel "@settings" or "@settings:<page id>": open settings on a page
            // (headless ui harness for the settings redesign).
            bool open_settings = (cmd[0]=='@' && cmd[1]=='s' && cmd[2]=='e' && cmd[3]=='t' &&
                                  cmd[4]=='t' && cmd[5]=='i' && cmd[6]=='n' && cmd[7]=='g' &&
                                  cmd[8]=='s' && (cmd[9]==0 || cmd[9]==':'));
            if (open_settings) {
                SerialLogger::Log("[gui-autorun] launching settings\r\n");
                SystemSettings::OpenPage(cmd[9]==':' ? cmd + 10 : nullptr);
            } else if (open_taskmgr) {
                SerialLogger::Log("[gui-autorun] launching task manager\r\n");
                DesktopEnvironment::LaunchTaskManager();
            } else if (open_firefox) {
                SerialLogger::Log("[gui-autorun] launching firefox (detached, no terminal)\r\n");
                DesktopEnvironment::LaunchFirefox();
            } else {
                SerialLogger::Log("[gui-autorun] launching terminal + queuing: ");
                SerialLogger::Log(g_gui_autorun_cmd);
                SerialLogger::Log("\r\n");
                // the boot hook owns a kernel terminal: the ring-3 terminal is a
                // separate process and has no in-kernel command queue.
                TerminalApp::OpenKernel();
                TerminalApp::EnqueueCommand(g_gui_autorun_cmd);
            }
            // test hook: kurono.guiterms=N opens N more terminal windows (the last one focused),
            // in every autorun mode so a detached firefox run can still get a shell.
            for (int ti = 0; ti < g_gui_extra_terms; ti++) TerminalApp::Open();
        }
        {   // kurono.ffafter=N (test hook, see kurono_kernel.cpp).
            static uint32_t s_ff_at = 0;
            if (g_gui_ff_after_s && !g_gui_autorun_armed) {
                if (!s_ff_at) s_ff_at = Timer::GetTicks() + g_gui_ff_after_s * 1000u;
                if ((int32_t)(Timer::GetTicks() - s_ff_at) >= 0) {
                    g_gui_ff_after_s = 0;
                    SerialLogger::Log("[gui-autorun] launching firefox (kurono.ffafter)\r\n");
                    DesktopEnvironment::LaunchFirefox();
                }
            }
        }

        if (g_term_test && !g_gui_autorun_armed) {
            static uint32_t s_tt_at = 0;
            if (!s_tt_at) s_tt_at = Timer::GetTicks() + 8000;
            if ((int32_t)(Timer::GetTicks() - s_tt_at) >= 0) {
                g_term_test = false;
                SerialLogger::Log("[termtest] opening a second terminal\r\n");
                TerminalApp::Open();
                TerminalApp::EnqueueCommand("help");
            }
        }
        if (g_ffreopen_left > 0 && !g_gui_autorun_armed) {
            static uint64_t s_reopen_next = 0;
            uint64_t tnow = Timer::GetTicks();
            if (s_reopen_next == 0) s_reopen_next = tnow + 5000;
            if ((int64_t)(tnow - s_reopen_next) >= 0) {
                s_reopen_next = tnow + 3000;
                if (RunShellCommandDetached("firefox")) {
                    g_ffreopen_left--;
                    SerialLogger::Log("[ffreopen] relaunch, left ");
                    SerialLogger::LogDec(g_ffreopen_left);
                    SerialLogger::Log("\r\n");
                }
            }
        }
        if (g_input_prof) iprof_log("preupd", iprof_us() - ip_top);
        gh.phase("de-update");
        if (ftrace) GfxTrace::Mark(GfxTrace::PH_WM);   // wm update/motion
        DesktopEnvironment::Update();
        wp_test_tick();

        gh.phase("post-update");
        if (DesktopEnvironment::ConsumeLogoutRequest()) {
            SerialLogger::Log("[Session] Logout requested\r\n");
            WindowManager::CloseAll();
            UserManager::Logout();
            ks.leave();   // not held for as long as nobody signs in
            LockScreen::Show();
            Keyboard::FlushBuffers();
            Mouse::SetAutoDraw(false);
            // the lock ui owned the scanned buffer: repaint everything.
            Graphics::MarkDirty(0, 0, Graphics::GetWidth(), Graphics::GetHeight());
            Graphics::MarkUIDirty();
            ks.leave();
            Scheduler::YieldNow();
            continue;
        }

        // a one-shot interactive prompt demo enabled by kurono.ksa.prompt. it runs once the
        // desktop has painted enough frames, and while the prompt is open the compositor and
        // input are starved: that block is the secure desktop.
        if (g_ksa_prompt_demo_armed && frame_counter > 90 &&
            (!g_ksa_prompt_demo_at_ms || Timer::GetRealMs64() >= g_ksa_prompt_demo_at_ms)) {
            g_ksa_prompt_demo_armed = false;
            SerialLogger::Log("[gui] firing interactive ksa prompt demo\r\n");
            if (g_ksa_prompt_demo_lock) ScreenPower::RequestLock();   // test: direct caller while locking
            ks.leave();   // the prompt waits on input
            KSA::PromptDemo(g_ksa_prompt_demo_cred);
            Graphics::MarkUIDirty();
            continue;   // repaint the desktop on the next iteration
        }

        // a one-shot animation demo enabled by kurono.kjdemo. after the desktop has painted
        // for a few seconds it runs the accent animation and posts a toast, preferring the
        // shipped script file.
        if (g_kj_demo_armed && frame_counter > 120) {
            g_kj_demo_armed = false;
            SerialLogger::Log("[gui] running kj-scripted animation demo\r\n");
            static char kj_out[512];
            int n = KJ::ExecFile("/kurono/scripts/accent_anim.kj", kj_out, sizeof(kj_out));
            if (n <= 0 || kj_out[0] == 0) {
                // fallback: same effect inline if the script file isn't present.
                static const char* SRC =
                    "kss.transition('window','accent', 600, 'outcubic');\n"
                    "kss.set('window','accent', 4292032130);\n"   // 0xFFE74C42 warm red
                    "ui.notify('KJ animation', 'accent eased by a kj script');\n"
                    "console.log('kjdemo: accent transition fired');\n";
                KJ::Execute(SRC, kj_out, sizeof(kj_out));
            }
            SerialLogger::Log("[kjdemo] ");
            SerialLogger::Log(kj_out);
            SerialLogger::Log("\r\n");
            Graphics::MarkUIDirty();
            ks.leave();   // ks lives across iterations now: release before the continue
            continue;
        }

        // refresh the task manager walk every few seconds of wall time, not every frame,
        // because at high refresh that would cost four times as much. kurono.gui.lazytm=1
        // refreshes only while the task manager is open, about once a second.
        {
            static uint32_t s_tm_refresh_ms = 0;
            static bool s_tm_was_open = false;
            uint32_t tm_now = Timer::GetRealMs();
            bool tm_open = TaskManagerApp::IsOpen();
            if (g_gui_lazytm && !tm_open) {
                if (s_tm_was_open) s_tm_refresh_ms = 0;   // refresh at the next open
            } else if (s_tm_refresh_ms == 0 ||
                       (uint32_t)(tm_now - s_tm_refresh_ms) >= (g_gui_lazytm ? 1000u : 5000u)) {
                s_tm_refresh_ms = tm_now;
                uint64_t tma = g_input_prof ? iprof_us() : 0;
                TaskManagerApp::RefreshProcesses();
                if (g_input_prof) iprof_log("taskmgr", iprof_us() - tma);
            }
            s_tm_was_open = tm_open;
        }
        // boot ram census once the desktop has settled: wall-clock based, not
        // frame-count based (a damage-gated idle desktop can render very few
        // frames, and a firefox autorun boot never reaches frame 300 before the
        // rig stops). also releases the kfs metadata caches.
        {
            static bool s_memboot_done = false;
            static uint32_t s_memboot_ms = 0;
            uint32_t nowm = Timer::GetRealMs();
            if (!s_memboot_done) {
                if (s_memboot_ms == 0) s_memboot_ms = nowm + 8000u;
                else if ((int32_t)(nowm - s_memboot_ms) >= 0 && !BootAnim::CoversScreen()) {
                    s_memboot_done = true;
                    MemBoot::OnDesktopIdle();
                }
            }
        }
        // the report walks heap/pmm stats and prints through the uart busy-wait:
        // none of it needs kls, and it held kls 80-120 ms once per boot.
        if (frame_counter == 300) { ks.leave(); KernelHeap::LogMemReport("desktop"); ks.enter(); }
        // frame pacing and the damage gate. a frame is drawn when the ui is dirty, something
        // is animating, or the safety fallback fires, and the fallback is spaced by the last
        // frame's cost so it uses little cpu under emulation.
        static uint32_t s_frame_cost_ms = 0;
        // per-phase cost counters for the [gui] line: tsc cycles spent in
        // Render() and in SwapBuffers()+present over the 60-frame window
        static uint64_t s_prof_render = 0, s_prof_swap = 0, s_prof_tsc0 = 0;
        static uint32_t s_prof_frames = 0;
        const uint32_t FALLBACK_MS = s_frame_cost_ms * 4 > 250u ? s_frame_cost_ms * 4 : 250u;
        // advance the kss tween engine first so animated values progress and the
        // Active() check inside ui_activity_active() reflects in-flight tweens. then
        // advance the stylesheet keyframe layer against that same clock.
        gh.phase("ticks");
        uint64_t iptk = g_input_prof ? iprof_us() : 0;
        KSS::Anim::Tick(Timer::GetRealMs());
        KSS::Sheet::Tick();
        DenjiApp::BackgroundTick();   // media player: closed-window cleanup, audio feed, next frame
        ff_main_ring_dump();   // firefox main-thread syscall ring, self-paced to 20s
        if (g_input_prof) iprof_log("ticks", iprof_us() - iptk);
        if (ftrace) GfxTrace::Mark(GfxTrace::PH_DMG);   // damage/dirty decision
        bool dirty    = Graphics::ConsumeUIDirty();
        if (Graphics::ConsumeFrameDue(Timer::GetRealMs())) dirty = true;
        bool active   = ui_activity_active();
        // kurono.input.latepoll=1: the sample is deferred to just before the
        // render, so pending pointer/key input must still open the gate here or
        // the frame that carries it would be skipped.
        if (g_input_late && gui_input_pending()) dirty = true;
        bool fallback = (Timer::GetRealMs() - last_render_ms) >= FALLBACK_MS;
        // the modal is composited every frame (hover/typed echo/mouse cursor)
        // and the desktop behind it keeps animating.
        if (Theme::Pending() || Theme::Switching() || ThemeTour::Running()) { dirty = true; active = true; }
        if (KSA::ModalActive()) { dirty = true; active = true; }
        if (KCast::PickerActive()) { dirty = true; active = true; }
        // kurono.fpsbench=1: composite every iteration and skip the frame
        // pacer, so [fps] measures the RENDER+PRESENT PIPELINE instead of the
        // damage gate. without this an idle desktop legitimately reports ~4fps
        // (the 250ms fallback) and any rendering change looks like noise. bench
        // only - it deliberately pegs a core.
        if (g_fps_bench) { dirty = true; active = true; }
        // kurono.pacetest=SECS: after the boot film, force full-rate frames for
        // SECS so the synthetic slow-frame injection has a window to fill.
        if (g_pace_test_secs) {
            uint32_t pt_now = Timer::GetRealMs();
            if (!g_pace_test_started && !BootAnim::Active() && !BootAnim::CoversScreen()) {
                g_pace_test_started = true;
                g_pace_test_until = pt_now + g_pace_test_secs * 1000u;
            }
            g_pace_test_on = g_pace_test_started && (int32_t)(g_pace_test_until - pt_now) > 0;
            if (g_pace_test_on) { dirty = true; active = true; }
        }
        // every 60 rendered frames, say what drove them: how many were dirty,
        // animation-driven (and by what), or the 250ms fallback. a desktop that
        // should be idle but renders flat out shows up here.
        gh.phase("dirty");
        {
            static uint32_t n_dirty = 0, n_active = 0, n_fallback = 0, t0 = 0;
            if (dirty || active || fallback) {
                if (dirty) n_dirty++; else if (active) n_active++; else n_fallback++;
                // report once at least 60 frames AND ~1 s have gone by: at 60 hz
                // that is the old "60 frames in ~1000ms" line, at 240 hz it is one
                // line per second instead of four (each line costs ~3 ms of
                // busy-waiting uart, more than half a 240 hz frame).
                uint32_t n_tot = n_dirty + n_active + n_fallback;
                uint32_t now = Timer::GetRealMs();
                if (n_tot >= 60 && ((uint32_t)(now - t0) >= 1000u || n_tot >= 2000u)) {
                    SerialLogger::Log("[gui] "); SerialLogger::LogDec((int)n_tot);
                    SerialLogger::Log(" frames in "); SerialLogger::LogDec((int)(now - t0));
                    SerialLogger::Log("ms last_cost="); SerialLogger::LogDec((int)s_frame_cost_ms);
                    {
                        // an idle window (fallback only, nothing damaged)
                        // reports zero: the fallback now skips the render, and
                        // the last real frame's cost is not this desktop's
                        // idle cost.
                        if (n_dirty == 0 && n_active == 0) { s_prof_render = s_prof_swap = 0; s_prof_frames = 0; }
                        uint64_t tsc_now = __builtin_ia32_rdtsc();
                        uint64_t span_ms = (uint64_t)(now - t0);
                        uint64_t cyc_us = (span_ms && s_prof_tsc0) ? (tsc_now - s_prof_tsc0) / (span_ms * 1000u) : 0;
                        uint32_t nf = s_prof_frames ? s_prof_frames : 1;
                        SerialLogger::Log("ms render_us="); SerialLogger::LogDec(cyc_us ? (int)(s_prof_render / cyc_us / nf) : 0);
                        SerialLogger::Log(" swap_us="); SerialLogger::LogDec(cyc_us ? (int)(s_prof_swap / cyc_us / nf) : 0);
                        s_prof_render = s_prof_swap = 0; s_prof_frames = 0; s_prof_tsc0 = tsc_now;
                        // hardware cursor frame accounting, only while the intel
                        // accel stage is enabled (kurono.igpu.accel=1), so the
                        // flag-off log line is byte for byte the old one.
                        if (IntelAccel::Enabled()) {
                            uint32_t ahw = 0, asw = 0, afail = 0;
                            uint64_t acyc = IntelAccel::TakeGuiStats(&ahw, &asw, &afail);
                            SerialLogger::Log(" accel=cursor hw="); SerialLogger::LogDec((int)ahw);
                            SerialLogger::Log(" sw="); SerialLogger::LogDec((int)asw);
                            SerialLogger::Log(" fail="); SerialLogger::LogDec((int)afail);
                            SerialLogger::Log(" cur_us="); SerialLogger::LogDec(cyc_us ? (int)(acyc / cyc_us / nf) : 0);
                        }
                        // stage 2 counters, only while zero-copy is live, so
                        // every other log line stays byte identical.
                        if (IntelAccel::ZeroCopyActive()) {
                            uint32_t zc_commits = 0, zc_fails = 0;
                            IntelAccel::TakeZeroCopyStats(&zc_commits, &zc_fails);
                            SerialLogger::Log(" zc=on commits="); SerialLogger::LogDec((int)zc_commits);
                            SerialLogger::Log(" zcfail="); SerialLogger::LogDec((int)zc_fails);
                        }
                        // stage 2b counters, only while the page flip is live:
                        // flips and deferred flips (a pipe still showing its
                        // last flip), the damage copied, the copy cost per
                        // frame and the worst vblank latch.
                        if (IntelAccel::FlipActive()) {
                            uint32_t fl_n = 0, fl_def = 0, fl_fail = 0, fl_lat = 0;
                            uint64_t fl_kb = 0, fl_cyc = 0;
                            IntelAccel::TakeFlipStats(&fl_n, &fl_def, &fl_fail, &fl_kb, &fl_cyc, &fl_lat);
                            SerialLogger::Log(" flip=on flips="); SerialLogger::LogDec((int)fl_n);
                            SerialLogger::Log(" defers="); SerialLogger::LogDec((int)fl_def);
                            SerialLogger::Log(" copy_kb="); SerialLogger::LogDec((int)fl_kb);
                            SerialLogger::Log(" copy_us="); SerialLogger::LogDec(cyc_us ? (int)(fl_cyc / cyc_us / nf) : 0);
                            SerialLogger::Log(" latch_max_us="); SerialLogger::LogDec((int)fl_lat);
                        }
                    }
                    SerialLogger::Log(" dirty="); SerialLogger::LogDec((int)n_dirty);
                    SerialLogger::Log(" active="); SerialLogger::LogDec((int)n_active);
                    SerialLogger::Log(" why="); SerialLogger::LogDec(g_active_why);
                    SerialLogger::Log(" fallback="); SerialLogger::LogDec((int)n_fallback);
                    SerialLogger::Log(" hz="); SerialLogger::LogDec((int)FramePacer::CurrentHz());
                    SerialLogger::Log(" lastdirty=0x");
                    SerialLogger::LogHex((uint32_t)(uintptr_t)Graphics::LastUIDirtyCaller());
                    SerialLogger::Log("\r\n");
                    n_dirty = n_active = n_fallback = 0; t0 = now;
                }
            }
        }
        if (dirty || active) last_activity_ms = Timer::GetRealMs();
        // page flip (kurono.igpu.flip=1): a pipe whose previous flip had not
        // latched yet kept its damage queued; land it between frames so an
        // idle desktop never leaves the slower screen one frame behind.
        if (IntelAccel::FlipBusy()) {
            SpinLockCpuGuard guard(g_fb_lock);
            IntelAccel::FlipService(true);
        }
        // if the fallback fires with nothing damaged, skip the render and keep the timer.
        if (!dirty && !active && fallback) {
            WaylandServer::PollClientLiveness();   // a dead client's window goes on an idle desktop too
            Graphics::Rect pending[1];
            if (Graphics::GetDirtyRects(pending, 1) == 0) {
                last_render_ms = Timer::GetRealMs();
                s_frame_cost_ms = 0;
                // no render happened this window: report a zero cost instead of
                // the last real frame's numbers.
                s_prof_render = s_prof_swap = 0; s_prof_frames = 0;
                s_prof_tsc0 = __builtin_ia32_rdtsc();
                bool idle_real = !BootAnim::Active() && !BootAnim::CoversScreen();
                FramePacer::OnFrame(0, 0, false, idle_real, false);
                g_pace_streak = false;
                // a client waiting on a frame callback would starve if only a
                // real present released it: an idle desktop still runs this
                // branch ~60x/s, so release pending wayland frame callbacks at
                // that pace (no compositing, just the callbacks).
                WaylandServer::DispatchPendingFrames();
                ks.leave();
                if (!g_gui_poke) Scheduler::SleepMs(16u);
                continue;
            }
        }
        if (!dirty && !active && !fallback) {
            // nothing to draw: sleep rather than busy-yield, which pegged a core while idle.
            // on kvm a short sleep wakes on time, and after two seconds the screen sleeps longer.
            ks.leave();
            // no damage means no present, but a client waiting on a frame
            // callback must still be paced to the display rate or it starves.
            // rate-limit to ~15 ms so the recently-active 1 ms sleep loop does
            // not turn into a 1 kHz callback storm.
            {
                static uint32_t s_fcb_disp_ms = 0;
                uint32_t nowms = Timer::GetRealMs();
                if (nowms - s_fcb_disp_ms >= 15u) { s_fcb_disp_ms = nowms; WaylandServer::DispatchPendingFrames(); }
            }
            if (g_gui_poke) Scheduler::YieldNow();
            else if (Timer::GetRealMs() - last_activity_ms < 2000u) Scheduler::SleepMs(1u);
            else Scheduler::SleepMs(16u);
            // an idle gap: the next frame is not "late". a gap of under two frames keeps the grid, though: it is an
            // app that needed a moment longer, not a desktop at rest.
            if (g_keep_grid && g_pace_streak && FramePacer::NowNs() - g_pace_last_start_ns < FramePacer::PeriodNs() * 2u) g_pace_gap = true;
            else g_pace_streak = false;
            continue;
        }
        // there is work. pace without halting, because a halted timer can be stretched by a
        // hypervisor. pace to the selected refresh rate on a fixed nanosecond grid, so the
        // cadence stays even. modes 1 and 3 are uncapped.
        uint64_t period_ns = (g_fps_bench == 1 || g_fps_bench == 3)
                                 ? 0ull : FramePacer::PeriodNs();
        const bool pace_grid = g_pace_streak;                    // the grid of the last frame still counts
        bool pace_continuous = g_pace_streak && !g_pace_gap;     // and for the rate policy: no gap at all
        g_pace_gap = false;
        bool pace_bogus = false;   // a deadline from another clock epoch was dropped
        uint64_t frame_start_ns = 0;
        {
            uint64_t now_ns = FramePacer::NowNs();
            // first frame after idle: anchor the grid here, but never closer
            // than one period after the previous frame started, so input that
            // trickles in between short idle sleeps cannot beat the cap. a last
            // start from another clock epoch (or one far in the future) must not
            // seed the grid: it would park every later deadline there.
            if (g_pace_due_ns == 0 || !pace_grid) {
                uint64_t last_ns = g_pace_last_start_ns;
                if (last_ns > now_ns + period_ns * 4u) last_ns = 0;
                uint64_t earliest = last_ns + period_ns;
                g_pace_due_ns = (last_ns && earliest > now_ns) ? earliest : now_ns;
            }
            // kurono.pace.vsync=1: when a display backend has reported a recent
            // vblank/flip latch, phase the grid on it instead of on the free tsc
            // grid (see FramePacer::NoteVblank). no source -> no change.
            if (period_ns) {
                uint64_t vdue = 0;
                if (FramePacer::PhaseLockDue(now_ns, period_ns, &vdue)) g_pace_due_ns = vdue;
            }
            ks.leave();
            if (ftrace) GfxTrace::PacerBegin();   // the wait is not frame work
            while (period_ns) {
                uint64_t now_ns = FramePacer::NowNs();
                // deadline reached or passed by a few us: do not wait. compare the subtraction against
                // 0, not the raw uint64, or a 1 us overshoot wraps to ~1.8e19 and looks like a huge
                // wait; 2^64/1000 truncates to the same 1271310319.
                if (now_ns >= g_pace_due_ns) break;
                uint64_t left = g_pace_due_ns - now_ns;
                // never wait several periods for one frame: a deadline from a
                // clock that stepped (or a corrupt last-start) is dropped and the
                // grid re-anchored below, never trusted.
                if (left > period_ns * 4u) {
                    static uint32_t s_bad = 0;
                    if (s_bad < 10) {
                        s_bad++;
                        SerialLogger::Log("[pace] bogus wait left_us=");
                        SerialLogger::LogDec((int)(left / 1000ull));
                        SerialLogger::Log(" period_us=");
                        SerialLogger::LogDec((int)(period_ns / 1000ull));
                        SerialLogger::Log("\r\n");
                    }
                    g_pace_due_ns = now_ns;   // re-anchor here, same clock read
                    pace_bogus = true;
                    break;
                }
                if (g_pace_spin) {
                    // kurono.pace.spin=1: yield the bulk as before, then spin the
                    // last ~200 us on the tsc, so no scheduler round trip sits
                    // between the deadline and the first draw call.
                    if (left > 200000ull) Scheduler::YieldNow();
                    else __asm__ __volatile__("pause" ::: "memory");
                }
                else if (g_pace_sleep && left > 3000000ull) Scheduler::SleepMs((uint32_t)(left / 1000000ull) - 2u);
                else Scheduler::YieldNow();
            }
            // the frame starts when the wait is over, before the late input: it
            // is the pacing grid's anchor and the lateness reference, not the
            // moment of the first draw.
            frame_start_ns = FramePacer::NowNs();
            ks.wait_ns = 0;   // lock waits of this frame are not its cost
            // the bogus-wait guard dropped a deadline we cannot trust: re-anchor
            // the whole grid on this frame instead of advancing the stale one,
            // or a continuous scene runs unpaced until the next idle gap.
            if (pace_bogus) g_pace_due_ns = frame_start_ns;
            if (ftrace) GfxTrace::PacerEnd(hal_pid_busy_ms(gui_pid));
            // kurono.input.latepoll=1: after the wait, outside kls (like the
            // loop-top poll) and time-charged to the frame, so the sample below
            // sees anything that arrived during the wait.
            if (g_input_late) {
                uint64_t ipl = g_input_prof ? iprof_us() : 0;
                if (ftrace) GfxTrace::Mark(GfxTrace::PH_IN);
                gui_poll_devices(true);
                if (g_input_prof) iprof_log("late-total", iprof_us() - ipl);
            }
            if (ftrace) {
                uint64_t kl0 = FramePacer::NowNs();
                ks.enter();
                uint64_t klw = FramePacer::NowNs() - kl0;
                GfxTrace::NoteKlsWait(klw);
                if (g_input_prof) iprof_log("late-kls-wait", klw / 1000ull);
            } else {
                ks.enter();
            }
            // the late input sample: right before the render. it can dirty the UI
            // after the gate, which is fine: this frame is already committed to
            // rendering and presenting.
            if (g_input_late) {
                uint64_t ipa = g_input_prof ? iprof_us() : 0;
                if (gui_apply_input(ftrace, gh)) dirty = true;
                if (g_input_prof) iprof_log("apply", iprof_us() - ipa);
            }
        }
        g_pace_last_start_ns = frame_start_ns;
        uint64_t frame_late_ns = (pace_continuous && frame_start_ns > g_pace_due_ns)
                                     ? frame_start_ns - g_pace_due_ns : 0;
        if (ftrace) GfxTrace::NotePacer((uint32_t)period_ns, frame_late_ns != 0);
        // frames that are not a real desktop (the boot animation covers the
        // screen or its tail plays over it) must not steer the pacer: their
        // cost is the film, not the desktop. an idle fallback frame also has
        // no work, so it can never count as load.
        bool pace_real = !BootAnim::Active() && !BootAnim::CoversScreen();
        bool pace_work = dirty || active;
        // next deadline: one period on from this one, or from now if this
        // frame was already more than a period late.
        if (frame_late_ns > period_ns || (pace_grid && !pace_continuous && frame_start_ns > g_pace_due_ns + period_ns)) g_pace_due_ns = frame_start_ns + period_ns;
        else g_pace_due_ns += period_ns;
        last_render_ms = Timer::GetRealMs();

        // no full-screen clear here. the damage list already repaints moved windows, and with
        // zero-copy a full clear would overwrite the buffer being scanned. framebuffer writes
        // are protected from other writers.
        gh.phase("render");
        // the setup's frame is prepared under kls and then drawn without it. Otherwise the
        // cpu0 services and the installer job spin on kls through the whole full screen
        // composite (8 s of audio@0 in 30 s, and a third longer install). the ksa prompt
        // still draws under kls.
        bool setup_nokls = false;
        const bool setup_draw = !BootAnim::CoversScreen() && setup_active_now;   // taken once at the loop top
        if (Scheduler::SchedV2() && setup_draw && !KSA::ModalActive()) {
            SetupScreen::Prepare();
            setup_nokls = SetupScreen::DrawsWithoutKls();
            if (setup_nokls) ks.leave();
        }
        // the render holds the gui lock and the framebuffer lock for the composite, not the
        // big lock. writers take the gui lock under the big lock. only a desktop composite
        // splits (kurono.setup.kls=1). kurono.kls.gui=global reverts.
        const bool body_holds_gui = ks.gui_used;
        const bool gui_off = !setup_draw && gui_lock_enabled() && !body_holds_gui;
        if (gui_off) ks.leave();              // the render runs off kls now
        {
            GuiLockGuard guig(gui_lock_enabled() && !setup_draw);   // recursive when the body already holds gui
            SpinLockCpuGuard guard(g_fb_lock);
            Graphics::GuiFrameEnter();   // the shell pump stands down for this frame
            if (g_early_cb && !setup_draw && !BootAnim::CoversScreen()) WaylandServer::DispatchFramesEarly();
            uint64_t gb_r0 = FramePacer::NowNs();   // gfx stats: render start
            uint64_t prof_a = __builtin_ia32_rdtsc();
            // while the boot scene covers the screen the desktop is not
            // composed; it is back before the reveal needs it
            int gb_passes = 1;
            if (ftrace) GfxTrace::Mark(GfxTrace::PH_WIN);   // composite
            // a theme change (or the screenshot walk) draws and presents its own frame
            const bool theme_frame = !setup_draw && !BootAnim::Active() && !BootAnim::CoversScreen() &&
                                     !KSA::ModalActive() && !LockScreen::EntryActive() &&
                                     (Theme::Step() || ThemeTour::Step());
            if (theme_frame) {
            } else if (setup_draw) {
                SetupScreen::Render(!setup_nokls);   // the setup draws the whole frame
            } else if (!BootAnim::CoversScreen()) {
                // the new look's modal keeps its dimmed backdrop and restores
                // only its own card rect: no desktop repaint per frame.
                const bool ksa_hold = KSA::ModalActive() && KSA::ModalBackdropReady();
                if (!ksa_hold) {
                // kurono.gfx.scissor=1: damaged regions only, never while the
                // boot film or a modal draws over the desktop.
                // the fps pill and the perf hud draw over the scene every
                // frame; with them on (and once after) the frame is full.
                static bool s_ovl_prev = false;
                bool ovl = UIConfig::Bool("ui.fps", false) || PerfHUD::IsVisible() || DisplayChange::Numbers();   // the numbers on the screens too
                if (Graphics::ScissorEnabled() && (ovl || s_ovl_prev)) Graphics::MarkFullScreenDirty();
                s_ovl_prev = ovl;
                if (Graphics::ScissorEnabled() && !BootAnim::Active() && !KSA::ModalActive() && !CameraPrompt::QuestionActive() && !LockScreen::EntryActive() && !KCast::PickerActive())
                    gb_passes = DesktopEnvironment::RenderScissored();
                else
                    DesktopEnvironment::Render();
                }
            }
            // modal on top of the live desktop, before the cursor + swap.
            // (not in a frame drawn without kls: it shows on the next one)
            if (!setup_nokls && KSA::ModalActive()) KSA::RenderPromptOverlay();
            s_prof_render += __builtin_ia32_rdtsc() - prof_a;

            frame_counter++;
            fps_counter++;
            uint32_t now_ms = Timer::GetRealMs();
            static bool show_fps = false;
            if (now_ms - last_fps_ms >= 1000) {
                displayed_fps = fps_counter;
                fps_counter = 0;
                last_fps_ms = now_ms;
                show_fps = UIConfig::Bool("ui.fps", false);
                // the 1hz [fps] serial mirror is for the fpsbench harness
                // only, so a default boot stays quiet.
                if (g_fps_bench) {
                    // mirror the framerate to serial, because a headless boot could not see it. it counts
                    // composited frames and the loop is damage gated, so an idle desktop legitimately
                    // shows a low number.
                    SerialLogger::Log("[fps] ");
                    SerialLogger::LogDec((int)displayed_fps);
                    SerialLogger::Log(" frames/s t=");
                    SerialLogger::LogDec((int)(now_ms / 1000u));
                    SerialLogger::Log("s\r\n");
                }
            }

            // fps pill, off unless ui.fps=on (f12 hud shows it too)
            if (show_fps && !theme_frame) {
                char fps_str[16] = "FPS ";
                char num_buf[8];
                int val = (int)displayed_fps;
                if (val == 0) { num_buf[0] = '0'; num_buf[1] = 0; }
                else {
                    char tmp[8]; int n = 0;
                    while (val > 0 && n < 7) { tmp[n++] = '0' + (val % 10); val /= 10; }
                    for (int i = 0; i < n; i++) num_buf[i] = tmp[n - 1 - i];
                    num_buf[n] = 0;
                }
                int si = 4;
                for (int i = 0; num_buf[i] && si < 14; i++) fps_str[si++] = num_buf[i];
                fps_str[si] = 0;
                int sw = Graphics::GetWidth();
                int pill_w = si * 8 + 16;
                int tx = sw - pill_w - 6;
                int py = 6 + Taskbar::TopInset();    // below the modern menu bar
                Graphics::FillRoundedRect(tx, py, pill_w, 22, 11, 0xB0101020);
                Graphics::DrawString(tx + 8, py + 4, fps_str, 0xFF00E676, 0xFF000000);
            }

            // performance hud overlay (toggle with f12).
            // the setup frame drawn without kls skips these two: the display
            // overlay can switch modes or open settings
            if (!setup_nokls && !theme_frame) {
                PerfHUD::Render(displayed_fps, displayed_fps ? 1000u / displayed_fps : 0u);
                // settings > displays: identify numbers + the keep-settings countdown
                DisplaySettings::Overlay();
            }

            uint64_t prof_b = __builtin_ia32_rdtsc();
            uint64_t gb_p0 = FramePacer::NowNs();   // gfx stats: present start
            if (!theme_frame) {
            LockScreen::EntryComposite();   // the desktop rises out of the lock screen, no-op after
            if (ftrace) GfxTrace::Mark(GfxTrace::PH_CUR);   // software cursor
            // where this iteration damaged for it
            if (g_in_last_mx >= 0) Mouse::DrawAt(g_in_last_mx, g_in_last_my);
            else Mouse::DrawAt(Mouse::mx, Mouse::my);
            BootAnim::Composite();   // no-op once the boot animation is done
            // input staleness at the photon: how long the sample this frame took
            // waited before it reached the screen. with the early poll the sample
            // sits before the pacer wait; with kurono.input.latepoll=1 it is
            // right before the render.
            if (ftrace && g_in_sample_us) GfxTrace::NoteInputEvent(g_in_sample_us);
            if (ftrace) GfxTrace::Mark(GfxTrace::PH_PRESENT);   // copy/flip/vblank
            if (HotSwap::PictureHeld() && !HotSwap::Going() && !ScreenPower::LockPending()) HotSwap::HoldPicture(false);   // the first picture of a swapped in kernel
            Graphics::SwapBuffers();
            }
            Graphics::PresentVirtioIfActive();   // push the frame to the host gpu when accelerated (no-op otherwise)
            if (!BootAnim::Active() && !BootAnim::CoversScreen()) { HwTrial::NoteDesktopPainted(); if (!HotSwap::PictureHeld()) HotSwap::NoteDesktop(); }   // drivers wait for this
            UiDiag::NotePresent();
            s_prof_swap += __builtin_ia32_rdtsc() - prof_b;
            s_prof_frames++;
            uint64_t gb_p1 = FramePacer::NowNs();
            GfxOracle::AfterPresent();   // kurono.gfx.oracle=1: checkpoint compare
            Graphics::GuiFrameLeave();
            WaylandServer::FramesDone();
            if (g_in_sample_us) DragLog::Input(TimeManager::NowUTC().us - g_in_sample_us);   // pointer to present
            GfxBench::FrameDone(gb_p0 - gb_r0, gb_p1 - gb_p0, gb_passes, period_ns, pace_continuous, frame_late_ns);
            if (ftrace) GfxTrace::FrameEnd(FramePacer::NowNs(), hal_pid_busy_ms(gui_pid));
        }
        // the frame's cost ends here. a lock retake after drawing only added waits
        // to it, and nothing below needs kls (kurono.gui.retake=1: take it back, as
        // before). the waits in enter() above are not cost either.
        const uint64_t pace_waited = ks.wait_ns;
        uint64_t frame_work_ns = FramePacer::NowNs() - frame_start_ns;
        if (frame_work_ns > pace_waited) frame_work_ns -= pace_waited;
        if (FrameCost::g_gui_retake && (setup_nokls || gui_off)) ks.enter();
        s_frame_cost_ms = Timer::GetRealMs() - last_render_ms;
        UiDiag::MaybeLog(WindowManager::IsDragging());
        if (period_ns) {
            // kurono.pacetest=SECS rig: inject a slow frame into the pacer for
            // SECS seconds, then let the real idle desktop recover. proves the
            // ladder on qemu, where no output runs above 60 hz. no hardware
            // effect.
            uint64_t pace_cost = FrameCost::g_gui_retake ? FramePacer::NowNs() - frame_start_ns : frame_work_ns;
            bool pace_cont = pace_continuous, pace_is_real = pace_real, pace_had_work = pace_work;
            if (g_pace_test_on) {
                pace_cost = 15000000ull;
                frame_late_ns = 10000000ull;
                pace_cont = true;
                pace_had_work = true;
            }
            FramePacer::OnFrame(pace_cost, frame_late_ns, pace_cont, pace_is_real, pace_had_work);
        }
        g_pace_streak = true;
        // animation wall-clock probe: how long a window-manager animation
        // (open/close/minimize springs) stayed active and how many frames it
        // got. the springs run on the ms clock, so active_ms must match at 60
        // and 240 hz while frames scale with the rate.
        {
            static bool s_anim_on = false;
            static uint32_t s_anim_t0 = 0, s_anim_frames = 0, s_anim_logs = 0;
            static uint64_t s_anim_prev = 0, s_anim_long = 0, s_anim_gap = 0, s_anim_wait = 0;   // worst frame, gap between frame starts, lock wait
            bool wm_anim = WindowManager::HasActiveAnimations();
            uint32_t an_now = Timer::GetRealMs();
            if (wm_anim && !s_anim_on) { s_anim_on = true; s_anim_t0 = an_now; s_anim_frames = 0; s_anim_prev = 0; s_anim_long = s_anim_gap = s_anim_wait = 0; }
            if (s_anim_on) {
                s_anim_frames++;
                if (frame_work_ns > s_anim_long) s_anim_long = frame_work_ns;
                if (s_anim_prev && frame_start_ns - s_anim_prev > s_anim_gap) s_anim_gap = frame_start_ns - s_anim_prev;
                if (pace_waited > s_anim_wait) s_anim_wait = pace_waited;
                s_anim_prev = frame_start_ns;
            }
            if (!wm_anim && s_anim_on) {
                s_anim_on = false;
                if (s_anim_logs < 64) {
                    s_anim_logs++;
                    SerialLogger::Log("[anim] wm active_ms=");
                    SerialLogger::LogDec((int)(an_now - s_anim_t0));
                    SerialLogger::Log(" frames=");
                    SerialLogger::LogDec((int)s_anim_frames);
                    SerialLogger::Log(" hz=");
                    SerialLogger::LogDec((int)FramePacer::CurrentHz());
                    SerialLogger::Log(" long_us="); SerialLogger::LogDec((int)(s_anim_long / 1000ull));
                    SerialLogger::Log(" gap_us="); SerialLogger::LogDec((int)(s_anim_gap / 1000ull));
                    SerialLogger::Log(" wait_us="); SerialLogger::LogDec((int)(s_anim_wait / 1000ull));
                    SerialLogger::Log("\r\n");
                }
            }
        }

        // Hand the CPU back so the other tiers progress.
        gh.phase("end");
        ks.leave();
        Scheduler::YieldNow();
    }
}

// watchdog: every 5 s, verify the graphics main loop ticked within the last
// 3 s. on a stall, log to serial and attempt to reinitialize the display
// backend. a healthy gui loop refreshes g_last_frame_ms every frame, so this
// never fires under normal operation.
[[noreturn]] static void WatchdogProcessEntry() {
    SerialLogger::Log("[watchdog] online\r\n");
    int consecutive = 0;
    int tick_n = 0;
    for (;;) {
        Scheduler::SleepMs(1000);
        FreezeRec::Poll();   // the other freeze monitor heartbeat
        if (++tick_n < 5) continue;
        tick_n = 0;
        uint32_t last = g_last_frame_ms;
        if (last == 0) { consecutive = 0; continue; } // gui loop not started yet
        uint32_t now = Timer::GetRealMs();
        // only treat the gui as truly hung after a LONG (>8s) gap confirmed
        // across two consecutive checks (~13s total). the old 3s/one-shot rule
        // tripped on transient boot/heavy-frame slowness, and then reinit'd the
        // display WITHOUT g_fb_lock - racing the gui's render, tearing the
        // framebuffer state, and cascading into more stalls + reinits.
        if (now > last && (now - last) > 8000) {
            if (++consecutive >= 2) {
                SerialLogger::Log("[watchdog] graphics loop hung >13s; reinitializing display (satoru)\r\n");
                // hold g_fb_lock so the reinit never runs concurrently with a
                // render in progress.
                {
                    SpinLockCpuGuard guard(g_fb_lock);
                    DisplayManager::Init();
                }
                g_last_frame_ms = Timer::GetRealMs();
                consecutive = 0;
            }
        } else {
            consecutive = 0;
        }
    }
}

// test only: kurono.kls.holdtest=LO-HI holds the big kernel lock busy for LO to HI ms
// every 300 to 700 ms, the way a long munmap or page fault does on the laptop
static int g_holdtest_lo = 0, g_holdtest_hi = 0;
void SetKlsHoldTest(int lo_ms, int hi_ms) { g_holdtest_lo = lo_ms; g_holdtest_hi = hi_ms < lo_ms ? lo_ms : hi_ms; }
[[noreturn]] static void KlsHoldTestEntry() {
    uint32_t rnd = 12345, holds = 0;
    Scheduler::SleepMs(8000);
    for (;;) {
        rnd = rnd * 1103515245u + 12345u;
        Scheduler::SleepMs(300 + (rnd >> 16) % 400);
        rnd = rnd * 1103515245u + 12345u;
        uint32_t d = (uint32_t)g_holdtest_lo + (rnd >> 16) % (uint32_t)(g_holdtest_hi - g_holdtest_lo + 1);
        KlsSection ks; ks.enter();
        uint64_t t0 = Timer::GetRealMs64();
        while (Timer::GetRealMs64() - t0 < d) __asm__ __volatile__("pause");
        ks.leave();
        if ((++holds % 20) == 1) { SerialLogger::Log("[holdtest] holds="); SerialLogger::LogDec((int)holds); SerialLogger::Log("\r\n"); }
    }
}

// test only: kurono.tonetest=1 plays a steady 440 Hz sine through the mixer, keeping
// ahead_ms queued in the stream the way a player's buffer does; it never takes the big
// lock. tonetest=2 also changes volume, mute, pause and resume on a fixed schedule, so
// a click detector on the far end has something to find
static int g_tonetest = 0, g_tonetest_ahead = 200;
void SetToneTest(int mode, int ahead_ms) { g_tonetest = mode; if (ahead_ms > 0) g_tonetest_ahead = ahead_ms; }
[[noreturn]] static void ToneTestEntry() {
    static int16_t chunk[2 * 1024];
    Scheduler::SleepMs(7000);
    AudioMixer::StreamID id = AudioServer::OpenStream("tonetest", AudioFormat::FMT_S16_LE, 48000, 2);
    SerialLogger::Log("[tonetest] begin\r\n");
    uint32_t phase = 0, step = 0;
    const uint32_t inc = (uint32_t)(((uint64_t)440 << 16) / 48000);
    uint32_t next_act = Timer::GetRealMs() + 3000, t_log = Timer::GetRealMs();
    for (;;) {
        Scheduler::SleepMs(5);
        const uint32_t ahead = (uint32_t)g_tonetest_ahead * 48u;
        for (int guard = 0; guard < 64; guard++) {
            AudioMixer::StreamStats st = AudioMixer::GetStats(id);
            uint64_t q = st.frames_written - st.frames_consumed;
            if (q + 480 > ahead) break;
            uint32_t ph = phase;
            for (uint32_t i = 0; i < 480; i++) {
                int32_t x = (int32_t)(ph & 0x7FFF);
                int32_t y = (x * (32768 - x)) >> 13;
                if (ph & 0x8000) y = -y;
                chunk[2 * i] = chunk[2 * i + 1] = (int16_t)(y * 3 / 4);
                ph = (ph + inc) & 0xFFFF;
            }
            uint32_t w = AudioServer::WriteStream(id, chunk, 480);
            phase = (phase + inc * w) & 0xFFFF;
            if (w < 480) break;
        }
        uint32_t now = Timer::GetRealMs();
        if (now - t_log >= 10000) {
            t_log = now;
            AudioMixer::StreamStats st = AudioMixer::GetStats(id);
            SerialLogger::Log("[tonetest] mixer_underruns="); SerialLogger::LogDec((int)st.underruns); SerialLogger::Log("\r\n");
        }
        if (g_tonetest >= 2 && (int32_t)(now - next_act) >= 0) {
            next_act = now + 1500;
            const char* what = "";
            switch (step++ % 6) {
                case 0: AudioMixer::SetMasterVolume(30); what = "vol30"; break;
                case 1: AudioMixer::SetMasterVolume(80); what = "vol80"; break;
                case 2: AudioMixer::SetMasterMute(true); what = "mute"; break;
                case 3: AudioMixer::SetMasterMute(false); what = "unmute"; break;
                case 4: AudioServer::PauseStream(id, true); what = "pause"; break;
                case 5: AudioServer::PauseStream(id, false); what = "resume"; break;
            }
            SerialLogger::Log("[tonetest] "); SerialLogger::Log(what); SerialLogger::Log("\r\n");
        }
    }
}

// plug-in work off the input paths: a new device's enumeration and the hub scan held the
// input lock for as long as they waited
static bool g_hotplug_thread = true;   // kurono.usb.hotplugthread=0
void SetHotplugThread(bool on) { g_hotplug_thread = on; }
static void HotplugYield() {
    uint32_t usb_depth = USB::IoReleaseAll();
    g_input_lock.Unlock();
    Scheduler::SleepMs(1);
    for (;;) {
        g_input_lock.Lock();
        if (!usb_depth) break;
        if (USB::IoTryLock()) {
            for (uint32_t d = 1; d < usb_depth; d++) USB::IoLock();
            break;
        }
        g_input_lock.Unlock();
        Scheduler::SleepMs(1);
    }
}
[[noreturn]] static void UsbHotplugEntry() {
    Process* me = Scheduler::GetCurrentProcess();
    USB::StartHotplug(me ? (uint32_t)me->pid : 0, HotplugYield);
    for (;;) {
        g_input_lock.Lock();
        USB::ServiceHotplug();
        g_input_lock.Unlock();
        Scheduler::SleepMs(20);
    }
}

int SpawnAll() {
    // Order matters: REALTIME first so it wins ties on tier scan.
    int created = 0;
    if (Scheduler::SpawnKernelProcess("timekeeper", TimekeeperProcessEntry,
                                      PRIO_REALTIME, 64, 1024)) created++;
    if (Scheduler::SpawnKernelProcess("scheduler", SchedulerProcessEntry,
                                      PRIO_REALTIME, 64, 1024)) created++;
    if (Scheduler::SpawnKernelProcess("network",   NetworkProcessEntry,
                                      PRIO_HIGH,   64,  2048)) created++;
    if (g_hotplug_thread) USB::ExpectHotplug();
    if (Scheduler::SpawnKernelProcess("input",     InputProcessEntry,
                                      PRIO_HIGH,   64,  2048)) created++;
    if (Scheduler::SpawnKernelProcess("audio",     AudioProcessEntry,
                                      PRIO_HIGH,   128, 4096)) created++;
    if (!g_audio_kls_pump &&
        Scheduler::SpawnKernelProcess("audiopace", AudioPaceEntry,
                                      PRIO_HIGH,   128, 4096)) created++;
    if (g_hotplug_thread) Scheduler::SpawnKernelProcess("usbhotplug", UsbHotplugEntry, PRIO_NORMAL, 64, 32 * 1024);
    if (g_holdtest_lo > 0) Scheduler::SpawnKernelProcess("holdtest", KlsHoldTestEntry, PRIO_NORMAL, 64, 4096);
    if (g_tonetest > 0) Scheduler::SpawnKernelProcess("tonetest", ToneTestEntry, PRIO_NORMAL, 64, 4096);
    if (Scheduler::SpawnKernelProcess("gui",       GUIProcessEntry,
                                      PRIO_NORMAL, 1024, 32 * 1024)) created++;
    if (Scheduler::SpawnKernelProcess("shell",     ShellProcessEntry,
                                      PRIO_NORMAL, 512, 8192)) created++;
    if (Scheduler::SpawnKernelProcess("logging",   LoggingProcessEntry,
                                      PRIO_LOW,    64,  2048)) created++;
    if (Scheduler::SpawnKernelProcess("watchdog",  WatchdogProcessEntry,
                                      PRIO_LOW,    64,  2048)) created++;
    // network time: blocks in dns/udp waits, so it gets its own low-priority proc.
    if (Scheduler::SpawnKernelProcess("timesync",  Sntp::ProcessEntry,
                                      PRIO_LOW,    64,  8192)) created++;
    if (Scheduler::DetachedLaunch()) {
        // same stack budget as the shell: these run KuronoShell::Execute.
        if (Scheduler::SpawnKernelProcess("launcher0", LauncherProcessEntry<0>, PRIO_NORMAL, 512, 8192)) created++;
        if (Scheduler::SpawnKernelProcess("launcher1", LauncherProcessEntry<1>, PRIO_NORMAL, 512, 8192)) created++;
        if (Scheduler::SpawnKernelProcess("launcher2", LauncherProcessEntry<2>, PRIO_NORMAL, 512, 8192)) created++;
        if (Scheduler::SpawnKernelProcess("launcher3", LauncherProcessEntry<3>, PRIO_NORMAL, 512, 8192)) created++;
        if (Scheduler::SpawnKernelProcess("launcher4", LauncherProcessEntry<4>, PRIO_NORMAL, 512, 8192)) created++;
        if (Scheduler::SpawnKernelProcess("launcher5", LauncherProcessEntry<5>, PRIO_NORMAL, 512, 8192)) created++;
        if (g_kstack_test) Scheduler::SpawnKernelProcess("kt-overflow", KstackTestEntry, PRIO_LOW, 64, 64);
        if (g_term_workers) {
            if (Scheduler::SpawnKernelProcess("termworker0", TermWorkerEntry<0>, PRIO_NORMAL, 512, 8192)) created++;
            if (Scheduler::SpawnKernelProcess("termworker1", TermWorkerEntry<1>, PRIO_NORMAL, 512, 8192)) created++;
            if (Scheduler::SpawnKernelProcess("termworker2", TermWorkerEntry<2>, PRIO_NORMAL, 512, 8192)) created++;
            if (Scheduler::SpawnKernelProcess("termworker3", TermWorkerEntry<3>, PRIO_NORMAL, 512, 8192)) created++;
        }
    }
    if (g_appexit_secs)
        Scheduler::SpawnKernelProcess("appexit", appexit_entry, PRIO_HIGH, 64, 8192);
    return created;
}

} // namespace KernelProcesses
