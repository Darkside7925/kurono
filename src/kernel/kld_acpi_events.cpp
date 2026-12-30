#include "kld_acpi_events.h"
#include "kld_broker.h"
#include "../drivers/serial.h"
#include "../proc/scheduler.h"
#include "../proc/spinlock.h"
#include "../fs/kvfs.h"
#include "../system/hw_trial.h"
#include "../system/screen_power.h"

namespace KldAcpiEvents {

static bool g_enabled;
static Spinlock g_lock;
static int g_lid = -1, g_ac = -1, g_batt = -1;
static uint64_t g_last_ms;      // 0 = never reported
static uint64_t g_win_s, g_win_n;
static bool g_first_round;
constexpr uint64_t STALE_MS = 30000;
constexpr uint64_t MAX_PER_SEC = 20;

void SetEnabled(bool on) { g_enabled = on; }
bool Enabled() { return g_enabled; }

static void log_change(const char* what, int from, int to)
{
    SerialLogger::Log("[kld-acpi-events] ");
    SerialLogger::Log(what);
    SerialLogger::Log(" ");
    SerialLogger::LogDec(from);
    SerialLogger::Log("->");
    SerialLogger::LogDec(to);
    SerialLogger::Log("\r\n");
}

int64_t Report(uint32_t type, uint64_t value)
{
    if (!g_enabled) return KldBroker::KLD_EPERM;
    if (type != EV_LID && type != EV_AC && type != EV_STATUS) return KldBroker::KLD_EPERM;
    if (value > 4) return KldBroker::KLD_EINVAL;
    if ((type == EV_LID || type == EV_AC) && value > 1) return KldBroker::KLD_EINVAL;
    uint64_t now = Scheduler::NowMs();
    int from = -2, to = -2;
    const char* what = nullptr;
    {
        SpinLockGuard g(g_lock);
        if (now / 1000 != g_win_s) { g_win_s = now / 1000; g_win_n = 0; }
        if (++g_win_n > MAX_PER_SEC) return KldBroker::KLD_EBUSY;   // untrusted producer
        g_last_ms = now ? now : 1;
        if (type == EV_LID)   { from = g_lid;  g_lid = (int)value;  to = g_lid;  what = "lid"; }
        if (type == EV_AC)    { from = g_ac;   g_ac = (int)value;   to = g_ac;   what = "ac"; }
        if (type == EV_STATUS){ from = g_batt; g_batt = (int)value; to = g_batt; what = "battery"; }
    }
    if (what && from != to) log_change(what, from, to);
    // only a change: a boot with the lid already closed is a docked laptop
    if (type == EV_LID && from >= 0 && from != to) ScreenPower::LidChanged(to == 1);
    if (type == EV_STATUS && !__atomic_exchange_n(&g_first_round, true, __ATOMIC_ACQ_REL)) {
        // a whole round of acpi methods ran and the machine is alive
        HwTrial::St st;
        if (HwTrial::GetState("battery", &st) && st.marked) HwTrial::Healthy("battery");
    }
    return KldBroker::KLD_OK;
}

bool Known()
{
    SpinLockGuard g(g_lock);
    return g_enabled && g_last_ms && (Scheduler::NowMs() - g_last_ms) < STALE_MS;
}
bool OnAc() { return g_ac == 1; }
bool LidOpen() { return g_lid != 0; }
int BatteryCode() { return g_batt; }

[[noreturn]] void WatchEntry()
{
    char last[64] = { 0 };
    bool was_known = false;
    for (;;) {
        Scheduler::SleepMs(2000);
        char b[64];
        int n = KVFS::ReadFile("/system/run/kld/battery", b, sizeof(b) - 1);
        if (n < 0) n = 0;
        b[n] = 0;
        for (int i = 0; i < n; i++) if (b[i] == '\n') b[i] = 0;
        bool diff = false;
        for (int i = 0; i < 64; i++) { if (b[i] != last[i]) { diff = true; break; } if (!b[i]) break; }
        if (diff) {
            for (int i = 0; i < 64; i++) last[i] = b[i];
            SerialLogger::Log("[kld-power] file: ");
            if (!n) SerialLogger::Log("(absent)");
            for (int i = 0; i < n && b[i]; i++) {
                char c[2] = { b[i] == '\t' ? '/' : b[i], 0 };
                SerialLogger::Log(c);
            }
            SerialLogger::Log("\r\n");
        }
        bool k = Known();
        if (k != was_known) {
            SerialLogger::Log(k ? "[kld-power] reports live\r\n"
                                : "[kld-power] reports STALE (30 s without a report): platform code must not show a value\r\n");
            was_known = k;
        }
    }
}

}  // namespace KldAcpiEvents
// end of file.
