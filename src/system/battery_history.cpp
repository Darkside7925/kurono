// battery_history: see battery_history.h. one sample a minute in a 1440-entry ring, kept as a small
// text file under /etc (the persistent KFS subtree), so it survives a reboot. the graph reads
// 10-minute buckets and asks for time-aligned slots ending at "now", so a gap while the machine was
// off shows as an empty slot instead of a squeezed line.
#include "battery_history.h"
#include "../fs/kvfs.h"
#include "../kernel/time.h"
#include "../proc/spinlock.h"

namespace BatteryHistory {
namespace {

const char* kPath = "/etc/kurono/battery_history";
const int   IO_CAP = 24 * 1024;   // 1440 lines of "unix_min pct chg"

Sample   g_s[SAMPLES];            // index 0 = oldest
int      g_n = 0;
Spinlock g_lock;
char     g_io[IO_CAP];

int app(char* d, int p, const char* s) {
    while (s && *s && p < IO_CAP - 1) d[p++] = *s++;
    return p;
}
int adec(char* d, int p, uint32_t v) {
    char t[12]; int n = 0;
    if (!v) t[n++] = '0';
    while (v && n < 11) { t[n++] = (char)('0' + v % 10); v /= 10; }
    while (n && p < IO_CAP - 1) d[p++] = t[--n];
    return p;
}
// "123 45 1": minute, pct, charging.
bool parse_line(const char* s, int n, Sample* out) {
    int i = 0;
    while (i < n && (s[i] == ' ' || s[i] == '\t')) i++;
    uint32_t m = 0; int nd = 0;
    while (i < n && s[i] >= '0' && s[i] <= '9' && nd < 10) { m = m * 10u + (uint32_t)(s[i] - '0'); i++; nd++; }
    if (!nd) return false;
    while (i < n && (s[i] == ' ' || s[i] == '\t')) i++;
    int pct = 0; nd = 0;
    while (i < n && s[i] >= '0' && s[i] <= '9' && nd < 3) { pct = pct * 10 + (s[i] - '0'); i++; nd++; }
    if (!nd) return false;
    while (i < n && (s[i] == ' ' || s[i] == '\t')) i++;
    int chg = 0; nd = 0;
    while (i < n && s[i] >= '0' && s[i] <= '9' && nd < 2) { chg = chg * 10 + (s[i] - '0'); i++; nd++; }
    if (!nd) return false;
    out->unix_min = m;
    out->pct = (uint8_t)(pct < 0 ? 0 : (pct > 100 ? 100 : pct));
    out->chg = (uint8_t)(chg != 0);
    return true;
}

}  // namespace

void Init() {
    SpinLockGuard g(g_lock);
    g_n = 0;
    int n = KVFS::ReadFile(kPath, g_io, (uint32_t)IO_CAP - 1);
    if (n <= 0) return;
    g_io[n] = 0;
    int i = 0;
    while (i < n && g_n < SAMPLES) {
        int e = i;
        while (e < n && g_io[e] != '\n') e++;
        int p = i;
        while (p < e && (g_io[p] == ' ' || g_io[p] == '\t' || g_io[p] == '\r')) p++;
        if (p < e && g_io[p] != '#') {
            Sample s;
            if (parse_line(g_io + p, e - p, &s)) g_s[g_n++] = s;
        }
        i = e + 1;
    }
}

void AddSample(int pct, bool charging, uint32_t unix_s) {
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    Sample s;
    s.unix_min = unix_s / 60u;
    s.pct = (uint8_t)pct;
    s.chg = (uint8_t)(charging != 0);
    SpinLockGuard g(g_lock);
    // two samples in the same wall-clock minute: keep the newer one. a 0
    // timestamp (clock unknown, e.g. seed) is not deduplicated.
    if (g_n > 0 && s.unix_min != 0 && g_s[g_n - 1].unix_min == s.unix_min) {
        g_s[g_n - 1] = s;
        return;
    }
    if (g_n < SAMPLES) { g_s[g_n++] = s; return; }
    for (int i = 0; i < SAMPLES - 1; i++) g_s[i] = g_s[i + 1];
    g_s[SAMPLES - 1] = s;
}

int Count() {
    SpinLockGuard g(g_lock);
    return g_n;
}

bool Get(int i, Sample* out) {
    if (!out) return false;
    SpinLockGuard g(g_lock);
    if (i < 0 || i >= g_n) return false;
    *out = g_s[i];
    return true;
}

int BucketCount() {
    SpinLockGuard g(g_lock);
    int n = g_n;
    if (n <= 0) return 0;
    uint32_t now_min = (uint32_t)(TimeManager::NowUTC().us / 60000000ull);
    if (!now_min) return (n + 9) / 10;   // no wall clock: sequential groups
    return BUCKETS;
}

bool Bucket(int i, int* avg_pct, bool* any_charging) {
    if (!avg_pct || !any_charging) return false;
    *avg_pct = -1;
    *any_charging = false;
    uint32_t now_min = (uint32_t)(TimeManager::NowUTC().us / 60000000ull);
    SpinLockGuard g(g_lock);
    if (g_n <= 0) return false;
    if (!now_min) {   // no wall clock: 10 samples per bucket, oldest first
        int bc = (g_n + 9) / 10;
        if (i < 0 || i >= bc) return false;
        int start = i * 10, end = start + 10;
        if (end > g_n) end = g_n;
        long sum = 0; int cnt = 0;
        for (int k = start; k < end; k++) { sum += g_s[k].pct; if (g_s[k].chg) *any_charging = true; cnt++; }
        if (cnt) *avg_pct = (int)(sum / cnt);
        return true;
    }
    if (i < 0 || i >= BUCKETS) return false;
    // window ends i slots before now: bucket BUCKETS-1 is the newest 10 min.
    uint32_t end   = now_min - (uint32_t)(BUCKETS - 1 - i) * 10u;
    uint32_t start = end - 10u;
    long sum = 0; int cnt = 0;
    for (int k = 0; k < g_n; k++) {
        uint32_t m = g_s[k].unix_min;
        if (!m || m < start || m >= end) continue;
        sum += g_s[k].pct;
        if (g_s[k].chg) *any_charging = true;
        cnt++;
    }
    if (cnt) *avg_pct = (int)(sum / cnt);
    return true;
}

uint32_t FirstUnixMinute() {
    SpinLockGuard g(g_lock);
    return g_n > 0 ? g_s[0].unix_min : 0;
}

void Save() {
    int len = 0;
    {
        SpinLockGuard g(g_lock);
        len = app(g_io, 0, "#kurono-battery-history v1\n");
        for (int i = 0; i < g_n && len < IO_CAP - 32; i++) {
            len = adec(g_io, len, g_s[i].unix_min);
            len = app(g_io, len, " ");
            len = adec(g_io, len, g_s[i].pct);
            len = app(g_io, len, " ");
            len = adec(g_io, len, g_s[i].chg);
            len = app(g_io, len, "\n");
        }
        g_io[len] = 0;
    }
    KVFS::WriteString(kPath, g_io);
}

void Clear() {
    SpinLockGuard g(g_lock);
    g_n = 0;
}

void Seed24h() {
    Clear();
    uint32_t now_s = (uint32_t)(TimeManager::NowUTC().us / 1000000ull);
    uint32_t first_s = now_s > (uint32_t)(SAMPLES - 1) * 60u ? now_s - (uint32_t)(SAMPLES - 1) * 60u : 0;
    for (int i = 0; i < SAMPLES; i++) {
        int pct;
        bool chg;
        if (i < 480) {              // first 8 h: charging 20 -> 100
            chg = true;
            pct = 20 + (i * 80) / 480;
        } else if (i < 1200) {      // next 12 h: discharging 100 -> 25
            chg = false;
            pct = 100 - ((i - 480) * 75) / 720;
        } else {                    // last 4 h: back on the charger 25 -> 37
            chg = true;
            pct = 25 + ((i - 1200) * 12) / 240;
        }
        pct += (i % 97 == 0) ? -1 : (i % 89 == 0 ? 1 : 0);   // a little noise, deterministic
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        uint32_t secs = now_s ? first_s + (uint32_t)i * 60u : (uint32_t)i * 60u;
        AddSample(pct, chg, secs);
    }
    Save();
}

}  // namespace BatteryHistory

// end
