// camera start policy. kurono.camera=0 never starts it, and kurono.camera.vivid=1 uses
// a virtual test camera. otherwise a usb video camera starts it after the desktop,
// unless the privacy switch blocks it.
#include "camera.h"
#include "kld_auto.h"
#include "kld_v4l2.h"
#include "kld_supervisor.h"
#include "pmm.h"
#include "../drivers/usb_bridge.h"
#include "../drivers/serial.h"
#include "../linux/video_dev.h"
#include "../system/hw_trial.h"
#include "../proc/scheduler.h"
#include "../drivers/timer.h"

namespace Camera {

static bool token(const char* c, const char* t) {
    if (!c) return false;
    int n = (int)strlen(t);
    for (const char* p = c; *p; p++) {
        if ((p != c && p[-1] != ' ')) continue;
        int i = 0;
        while (i < n && p[i] == t[i]) i++;
        if (i == n && (!p[n] || p[n] == ' ')) return true;
    }
    return false;
}

static bool g_force;
static char g_arg[32];
static bool g_test_priv, g_test_inuse, g_test_onoff;
static bool g_test_replug, g_replug_sent;
static uint32_t g_replug_base;
static bool g_test_kill, g_kill_spawned;

static const char* flag_val(const char* c, const char* key, char* out, int cap) {
    if (!c) return nullptr;
    int kl = (int)strlen(key);
    for (const char* p = c; *p; p++) {
        if (p != c && p[-1] != ' ') continue;
        int i = 0; while (i < kl && p[i] == key[i]) i++;
        if (i != kl) continue;
        const char* v = p + kl; int n = 0;
        while (v[n] && v[n] != ' ' && n < cap - 1) { out[n] = v[n]; n++; }
        out[n] = 0;
        return out;
    }
    return nullptr;
}

static void launch_vivid() {
    if (!KldAuto::StartPlatformFamily("uvc", "vivid"))
        SerialLogger::Log("[camera] no camera container on this system (KLDUVC.ELF)\r\n");
}

// ends streams that lost their permission and reloads a container that will not
// release one. a process of its own: nothing the runner waits for holds it up.
[[noreturn]] static void tick_entry() {
    for (;;) { VideoDev::Tick(); Scheduler::SleepMs(50); }
}

[[noreturn]] static void kill_entry() {
    int done = 0;
    uint64_t free0 = 0;
    for (int r = 0; r < 50; r++) {
        int t = 0;
        while (!VideoDev::InUse() && t++ < 2000) Scheduler::SleepMs(20);
        if (!VideoDev::InUse()) { SerialLogger::Log("[camtest] kill: no stream, FAIL\r\n"); for (;;) Scheduler::SleepMs(60000); }
        Scheduler::SleepMs(60);
        uint32_t d0 = KldSupervisor::ReloadCount("uvc");
        if (KldSupervisor::RequestReload("uvc") < 0) {
            SerialLogger::Log("[camtest] kill: reload refused, FAIL\r\n");
            for (;;) Scheduler::SleepMs(60000);
        }
        t = 0;
        while (KldSupervisor::ReloadCount("uvc") == d0 && t++ < 2000) Scheduler::SleepMs(10);
        t = 0;
        while (KldV4l2::NodeCount() == 0 && t++ < 2000) Scheduler::SleepMs(10);
        if (KldV4l2::NodeCount() == 0) {
            SerialLogger::Log("[camtest] kill: node did not return, FAIL\r\n");
            for (;;) Scheduler::SleepMs(60000);
        }
        done++;
        if (r == 9) {
            Scheduler::SleepMs(3000);
            free0 = PMM::GetFreeFrames();
        }
    }
    Scheduler::SleepMs(3000);
    int64_t delta = (int64_t)PMM::GetFreeFrames() - (int64_t)free0;
    bool ok = delta >= -64;
    SerialLogger::Log("[camtest] kill: 50 rounds dqbuf/ext complete, pmm_delta=");
    SerialLogger::LogDec((int)delta);
    SerialLogger::Log(ok ? " PASS\r\n" : " FAIL\r\n");
    (void)done;
    for (;;) Scheduler::SleepMs(60000);
}

[[noreturn]] static void runner_entry() {
    bool announced = false, off_said = false, started = false, failed = false;
    for (;;) {
        if (!VideoDev::Enabled()) {
            if (!off_said) {
                SerialLogger::Log("[camera] privacy switch is off, not starting\r\n");
                off_said = true;
            }
            Scheduler::SleepMs(200);
            continue;
        }
        off_said = false;
        bool have = UsbBridge::HaveCandidate(USB_BRIDGE_UVC);
        if (!started && !failed && (have || g_force)) {
            HwTrial::St st;
            if (HwTrial::GetState("camera", &st) &&
                (!st.enabled || st.marked || st.safe_boot ||
                 (st.flag_set && !st.flag_on) || (st.retry && st.waiting))) {
                Scheduler::SleepMs(200);
                continue;
            }
            if (!HwTrial::MayStart("camera")) {
                Scheduler::SleepMs(500);
                continue;
            }
            if (!VideoDev::Enabled()) {
                HwTrial::Failed("camera", "camera off in Settings");
                failed = true;
                continue;
            }
            if (!KldAuto::StartPlatformFamily("uvc", g_arg[0] ? g_arg : nullptr)) {
                HwTrial::Failed("camera", "no camera container (KLDUVC.ELF)");
                SerialLogger::Log("[camera] no camera container on this system (KLDUVC.ELF)\r\n");
                failed = true;
                continue;
            }
            bool ok = false;
            for (int i = 0; i < 100; i++) {
                if (KldV4l2::NodeCount() > 0) { ok = true; break; }
                Scheduler::SleepMs(100);
            }
            if (ok) {
                HwTrial::Healthy("camera");
                SerialLogger::Log("[camera] usb camera started\r\n");
                started = true;
                if (g_test_kill && !g_kill_spawned) {
                    g_kill_spawned = true;
                    Scheduler::SpawnKernelProcess("cam-kill", kill_entry, PRIO_LOW, 64, 16 * 1024);
                }
            } else {
                HwTrial::Failed("camera", "the camera driver did not start");
                SerialLogger::Log("[camera] usb camera container did not produce a video node\r\n");
                failed = true;
            }
            continue;
        }
        if (!started && !failed && !have && !announced) {
            SerialLogger::Log("[camera] no usb camera yet\r\n");
            announced = true;
        }
        if (g_test_replug && started && !g_replug_sent && KldV4l2::NodeCount() > 0) {
            g_replug_sent = true;
            g_replug_base = UsbBridge::ReattachCount();
            UsbBridge::SimulateGone(USB_BRIDGE_UVC);
            SerialLogger::Log("[camtest] replug: camera unplugged\r\n");
        }
        if (g_test_replug && g_replug_sent && UsbBridge::ReattachCount() > g_replug_base &&
            KldV4l2::NodeCount() > 0) {
            static uint32_t back_ms;
            if (!back_ms) back_ms = Timer::GetRealMs();
            else if (Timer::GetRealMs() - back_ms > 500u) {
                SerialLogger::Log("[camtest] replug: reattached and node back PASS\r\n");
                g_test_replug = false;
            }
        }
        if (g_test_priv && started) {
            if (VideoDev::InUse()) {
                if (!g_test_inuse) g_test_inuse = true;
                else if (!g_test_onoff) {
                    g_test_onoff = true;
                    VideoDev::SetEnabled(false);
                    SerialLogger::Log("[camtest] privacy off while streaming\r\n");
                    Scheduler::SleepMs(1500);
                    VideoDev::SetEnabled(true);
                    SerialLogger::Log("[camtest] privacy on again\r\n");
                }
            }
        }
        Scheduler::SleepMs(500);
    }
}

void Start(const char* cmdline) {
    g_force = false;
    g_arg[0] = 0;
    g_test_priv = token(cmdline, "kurono.camtest=privacy");
    g_test_replug = token(cmdline, "kurono.camtest=replug");
    g_replug_sent = false;
    g_replug_base = 0;
    g_test_kill = token(cmdline, "kurono.camtest=kill50");
    g_kill_spawned = false;
    {
        char tv[32];
        if (flag_val(cmdline, "kurono.camera.arg=", tv, sizeof(tv))) {
            int i = 0; while (tv[i] && i < (int)sizeof(g_arg) - 1) { g_arg[i] = tv[i]; i++; }
            g_arg[i] = 0;
        }
    }
    if (token(cmdline, "kurono.camera=0")) {
        SerialLogger::Log("[camera] off (kurono.camera=0)\r\n");
        return;
    }
    if (token(cmdline, "kurono.camera=1")) g_force = true;
    KldSupervisor::SetEnabled(true);      // a hung camera container must be restartable (kurono.kld.sup=0 wins)
    Scheduler::SpawnKernelProcess("camera-tick", tick_entry, PRIO_LOW, 64, 16 * 1024);
    if (token(cmdline, "kurono.camera.vivid=1")) {
        if (!VideoDev::Enabled()) {
            SerialLogger::Log("[camera] privacy switch is off, not starting\r\n");
            return;
        }
        launch_vivid();
        return;
    }
    Scheduler::SpawnKernelProcess("camera-start", runner_entry, PRIO_LOW, 64, 16 * 1024);
}

}  // namespace Camera
