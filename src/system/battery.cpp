// battery: see battery.h.
#include "battery.h"
#include "../fs/kvfs.h"
#include "../kernel/kld_acpi_events.h"
#include "../drivers/timer.h"

namespace Battery {
namespace {
bool     g_present = false;
int      g_pct = -1, g_min = -1;
State    g_state = S_UNKNOWN;
uint32_t g_at = 0;

// fake source (kurono.battfake=PCT[,drain_pct_per_min[,charging]]). only ever
// set from that boot flag or the boot test; never active on a real boot.
bool     g_fake = false;
bool     g_fake_chg = false;
int      g_fake_drain = 0;     // percent per minute
uint32_t g_fake_last = 0;      // ms of the last advance
uint32_t g_fake_acc = 0;       // ms * pct/min remainder

void sapp(char* d, int cap, const char* s) { int n = 0; while (d[n]) n++; while (s && *s && n < cap - 1) d[n++] = *s++; d[n] = 0; }
void sdec(char* d, int cap, int v) {
    char t[12]; int n = 0;
    if (v <= 0) t[n++] = '0';
    while (v > 0 && n < 11) { t[n++] = (char)('0' + v % 10); v /= 10; }
    char r[12]; int k = 0; while (n) r[k++] = t[--n]; r[k] = 0;
    sapp(d, cap, r);
}
bool pre(const char* s, const char* p) { while (*p) if (*s++ != *p++) return false; return true; }
}  // namespace

void Tick() {
    uint32_t now = Timer::GetRealMs();
    if (g_fake) {
        // advance by real elapsed time; a pinned test reading (drain 0) stays.
        if (!g_fake_last) g_fake_last = now ? now : 1;
        uint32_t dt = now - g_fake_last;
        g_fake_last = now;
        if (g_fake_drain > 0 && dt) {
            g_fake_acc += dt * (uint32_t)g_fake_drain;
            while (g_fake_acc >= 60000u) {
                g_fake_acc -= 60000u;
                if (g_fake_chg) { if (g_pct < 100) g_pct++; }
                else            { if (g_pct > 0)   g_pct--; }
            }
            g_state = g_fake_chg ? S_CHARGING : S_DISCHARGING;
            g_min = g_fake_chg ? ((100 - g_pct) / g_fake_drain) : (g_pct / g_fake_drain);
        }
        g_present = true;
        return;
    }
    if (g_at && now - g_at < 5000u) return;
    g_at = now ? now : 1;
    // the file stays behind when its container dies: without a report in the
    // last 30 s its number is old, and an old 4 % must not shut anything down.
    if (!KldAcpiEvents::Known()) { g_present = false; return; }
    char b[96];
    int n = KVFS::ReadFile("/system/run/kld/battery", b, sizeof(b) - 1);
    if (n <= 0) { g_present = false; return; }
    b[n] = 0;
    int i = 0, pct = 0, nd = 0;
    while (b[i] >= '0' && b[i] <= '9' && nd < 3) { pct = pct * 10 + (b[i] - '0'); i++; nd++; }
    if (!nd || b[i] != '\t') { g_present = false; return; }
    i++;
    const char* st = b + i;
    g_state = pre(st, "charging") ? S_CHARGING : pre(st, "discharging") ? S_DISCHARGING
            : pre(st, "full") ? S_FULL : S_UNKNOWN;
    while (b[i] && b[i] != '\t' && b[i] != '\n') i++;
    int mins = -1;
    if (b[i] == '\t') {
        i++;
        if (b[i] >= '0' && b[i] <= '9') { mins = 0; while (b[i] >= '0' && b[i] <= '9') { mins = mins * 10 + (b[i] - '0'); i++; } }
    }
    // "0 unknown" is how the container says the battery could not be read. a real
    // level with an unknown state is a battery held below full on the charger.
    if (g_state == S_UNKNOWN && pct == 0) { g_present = false; return; }
    g_pct = pct > 100 ? 100 : pct;
    g_min = mins;
    g_present = true;
}

// fake source for QEMU and tests (pair batt, DS). never active without the boot flag.
void SetFake(int pct, int drain_pct_per_min, bool charging) {
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    if (drain_pct_per_min < 0) drain_pct_per_min = 0;
    g_fake = true;
    g_fake_chg = charging;
    g_fake_drain = drain_pct_per_min;
    g_pct = pct;
    g_state = charging ? S_CHARGING : S_DISCHARGING;
    g_min = drain_pct_per_min > 0
                ? (charging ? ((100 - pct) / drain_pct_per_min) : (pct / drain_pct_per_min))
                : -1;
    g_fake_last = Timer::GetRealMs();
    g_fake_last = g_fake_last ? g_fake_last : 1;
    g_fake_acc = 0;
    g_present = true;
}

// test injection: pin a reading with no drain (kurono.batttest=1).
void SetFakeReading(int pct, State st, int minutes) {
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    g_fake = true;
    g_fake_drain = 0;
    g_fake_chg = (st == S_CHARGING || st == S_FULL);
    g_pct = pct;
    g_state = st;
    g_min = minutes;
    g_present = true;
}

bool Present() { return g_present; }
int Percent() { return g_pct; }
State GetState() { return g_state; }
int Minutes() { return g_min; }

void Describe(char* out, int cap) {
    out[0] = 0;
    if (!g_present) { sapp(out, cap, "No battery"); return; }
    if (g_state == S_CHARGING) sapp(out, cap, "Charging");
    else if (g_state == S_FULL) sapp(out, cap, "Fully charged");
    else { sdec(out, cap, g_pct); sapp(out, cap, "%"); }
    if (g_min > 0 && g_state != S_FULL) {
        sapp(out, cap, g_state == S_CHARGING ? ", " : ", ");
        if (g_min >= 60) { sdec(out, cap, g_min / 60); sapp(out, cap, " h "); }
        sdec(out, cap, g_min % 60); sapp(out, cap, " min");
        sapp(out, cap, g_state == S_CHARGING ? " until full" : " left");
    }
}

}  // namespace Battery

// end of file.
