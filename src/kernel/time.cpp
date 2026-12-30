#include "../proc/stress.h"
#include "time.h"
#include "tz.h"
#include "../drivers/rtc.h"
#include "../drivers/timer.h"
#include "../fs/kvfs.h"
#include "../drivers/serial.h"
#include "../drivers/graphics.h"

uint32_t TimeManager::boot_utc_s = 0;
uint32_t TimeManager::monotonic_ms = 0;
uint32_t TimeManager::pit_hz = 1000;
int32_t TimeManager::tz_minutes = 0;
bool TimeManager::dst_on = false;
int32_t TimeManager::ntp_offset_s = 0;
bool TimeManager::rtc_ok = false;
bool TimeManager::battery_ok = false;
bool TimeManager::allow_adjust = false;
uint64_t TimeManager::last_rtc_sync_us = 0;
char TimeManager::zone_name[40] = {0};
int  TimeManager::zone_index = -1;

// the generated table, linked into .rodata (src/Makefile). weak so a build
// without the blob still links and simply has no zones.
extern const uint8_t _binary_tzdb_bin_start[] __attribute__((weak));
extern const uint8_t _binary_tzdb_bin_end[]   __attribute__((weak));

static uint32_t clock_sets = 0;   // times the wall clock was set

void TimeManager::SelectPIT(uint32_t hz) { pit_hz = hz ? hz : 1000; }

void TimeManager::Init() {
    RTC::Date d; RTC::Time t;
    rtc_ok = RTC::ReadDateTime(d, t);
    battery_ok = RTC::BatteryOk();
    uint32_t u = rtc_ok ? to_unix_s(d.year, d.mon, d.dom, t.h, t.m, t.s) : 0;
    boot_utc_s = u;
    monotonic_ms = 0;
    ntp_offset_s = 0;
    last_rtc_sync_us = 0;
    if (!TzDb::Ready() && _binary_tzdb_bin_start && _binary_tzdb_bin_end) {
        size_t n = (size_t)(_binary_tzdb_bin_end - _binary_tzdb_bin_start);
        if (!TzDb::Init(_binary_tzdb_bin_start, n))
            SerialLogger::Log("[tz] the zone table was refused\r\n");
    }
}

uint32_t TimeManager::MonoMs() {
    static uint64_t s_base = 0;
    static bool s_set = false;
    const uint64_t t = Timer::GetRealMs64();
    if (!Timer::TscClock()) return monotonic_ms;
    if (!s_set) { s_base = t - monotonic_ms; s_set = true; }
    return (uint32_t)(t - s_base);
}

void TimeManager::SetTimezoneMinutes(int32_t minutes) { tz_minutes = minutes; }
void TimeManager::EnableDST(bool on) { dst_on = on; }

SysTime TimeManager::NowUTC() {
    // socket, poll and select timeouts read this: from the hardware clock, not from a
    // count that stood still while no process got round to adding to it.
    const uint32_t mono = MonoMs();
    uint32_t sub_us = 0;
    uint64_t secs = (uint64_t)boot_utc_s + (uint64_t)ntp_offset_s + (uint64_t)(mono / 1000u);
    uint32_t rem_ms = (uint32_t)(mono % 1000u);
    uint64_t now_us = secs * 1000000ull + (uint64_t)rem_ms * 1000ull + (uint64_t)sub_us;
    SysTime r; r.us = now_us; return r;
}

uint64_t TimeManager::RealtimeBaseSeconds() {
    return (uint64_t)boot_utc_s + (uint64_t)ntp_offset_s;
}

// real time zones
bool TimeManager::SetZone(const char* name) {
    if (!name || !name[0] || (name[0] == 'M' && name[1] == 'a' && name[2] == 'n')) {
        zone_index = -1; zone_name[0] = 0;
        SyncKlsZone();
        return true;
    }
    if (!TzDb::Ready()) return false;
    int i = TzDb::FindZone(name);
    if (i < 0) return false;
    int k = 0;
    for (; name[k] && k < (int)sizeof(zone_name) - 1; k++) zone_name[k] = name[k];
    zone_name[k] = 0;
    zone_index = i;
    SyncKlsZone();
    return true;
}

const char* TimeManager::Zone() { return zone_name; }
bool TimeManager::ZoneExists(const char* name) { return TzDb::Ready() && name && TzDb::FindZone(name) >= 0; }
int TimeManager::ZoneCount() { return TzDb::Ready() ? TzDb::ZoneCount() : 0; }
const char* TimeManager::ZoneNameAt(int i) { return TzDb::Ready() ? TzDb::ZoneName(i) : nullptr; }

bool TimeManager::LocalAtUTC(SysTime utc, int32_t* offset, bool* dst, const char** abbr) {
    if (zone_index >= 0 && TzDb::Ready()) {
        TzResult r;
        int64_t s = (int64_t)(utc.us / 1000000ull);
        if (TzDb::LocalFromUtc(zone_index, s, &r)) {
            if (offset) *offset = r.offset;
            if (dst) *dst = r.dst;
            if (abbr) *abbr = r.abbr;
            return true;
        }
    }
    int32_t off = tz_minutes * 60 + (dst_on ? 3600 : 0);
    if (offset) *offset = off;
    if (dst) *dst = dst_on;
    if (abbr) *abbr = dst_on ? "LOCAL" : "UTC";
    return false;
}

int64_t TimeManager::ToLocal(int64_t utc_s) {
    if (zone_index >= 0 && TzDb::Ready()) {
        TzResult r;
        if (TzDb::LocalFromUtc(zone_index, utc_s, &r)) return utc_s + r.offset;
    }
    return utc_s + tz_minutes * 60 + (dst_on ? 3600 : 0);
}

int64_t TimeManager::ToUTC(int64_t local_s) {
    if (zone_index >= 0 && TzDb::Ready()) {
        int64_t u = 0;
        if (TzDb::UtcFromLocal(zone_index, local_s, &u)) return u;
        return u;   // a gap: the transition instant is the best answer
    }
    return local_s - tz_minutes * 60 - (dst_on ? 3600 : 0);
}

SysTime TimeManager::NowLocal() {
    SysTime u = NowUTC();
    if (zone_index >= 0 && TzDb::Ready()) {
        TzResult r;
        if (TzDb::LocalFromUtc(zone_index, (int64_t)(u.us / 1000000ull), &r)) {
            SysTime s; s.us = (uint64_t)((int64_t)u.us + (int64_t)r.offset * 1000000ll); return s;
        }
    }
    int64_t off = (int64_t)tz_minutes * 60ll * 1000000ll;
    if (dst_on) off += 3600ll * 1000000ll;
    SysTime r; r.us = (uint64_t)((int64_t)u.us + off); return r;
}

DateTime TimeManager::NowUTCDateTime() {
    uint32_t now_s = boot_utc_s + ntp_offset_s + (MonoMs() / 1000u);
    return breakdown_s(now_s);
}

DateTime TimeManager::NowLocalDateTime() {
    uint32_t now_s = boot_utc_s + ntp_offset_s + (MonoMs() / 1000u);
    int64_t local_s = ToLocal((int64_t)now_s);
    // breakdown_s takes a positive 32-bit second count; a negative local time
    // (a western zone before 1970) does not happen on a real clock, but guard.
    if (local_s < 0) local_s = 0;
    return breakdown_s((uint32_t)local_s);
}

// put the zone where Linux programs find it: /etc/localtime as a real TZif
// (what libc opens when TZ is unset), /etc/timezone with the name (Debian's
// convention), and the zone's own file under /usr/share/zoneinfo so
// TZ=America/Denver also works. KLS maps /etc, /usr/share onto /system/...
// (ls_fs.cpp), so these are the paths its programs see.
void TimeManager::SyncKlsZone() {
    if (!TzDb::Ready()) return;
    if (zone_index < 0) {
        // manual offset. The fixed-offset TZif makes libc's /etc/localtime agree, and the POSIX string
        // serves programs that read /etc/TZ. Both come from one formatter. Use the POSIX sign. A name
        // written as "<UTC-07>" is read by musl as UTC.
        const int32_t off = tz_minutes * 60 + (dst_on ? 3600 : 0);
        char tz[48];
        int p = TzDb::FixedRule(tz, off, (int)sizeof(tz));
        tz[p] = 0;
        static uint8_t img[256];
        size_t n = TzDb::WriteFixedTzif(off, img, sizeof(img));
        if (n) {
            KVFS::Mkdirs("/system/etc");
            KVFS::WriteFile("/system/etc/localtime", img, (uint32_t)n);
        }
        KVFS::WriteString("/system/etc/timezone", "");
        KVFS::WriteString("/system/etc/TZ", tz);
        return;
    }
    static uint8_t img[1 << 16];
    size_t n = TzDb::WriteTzif(zone_index, img, sizeof(img));
    if (!n) return;
    KVFS::Mkdirs("/system/etc");
    KVFS::WriteFile("/system/etc/localtime", img, (uint32_t)n);
    KVFS::WriteString("/system/etc/timezone", zone_name);
    KVFS::WriteString("/system/etc/TZ", zone_name);
    char path[96];
    int p = 0;
    const char* pre = "/system/share/zoneinfo/";
    while (pre[p]) { path[p] = pre[p]; p++; }
    for (int k = 0; zone_name[k] && p < (int)sizeof(path) - 1; k++) path[p++] = zone_name[k];
    path[p] = 0;
    // mkdir the parent directories of a nested name (America/Denver)
    char dir[96];
    for (int k = 0; k <= p; k++) {
        dir[k] = path[k];
        if (path[k] == '/' && k > (int)sizeof(pre) - 1) {
            char save = dir[k]; dir[k] = 0;
            KVFS::Mkdirs(dir);
            dir[k] = save;
        }
    }
    KVFS::WriteFile(path, img, (uint32_t)n);
}

void TimeManager::AdjustUTC(int64_t) { }

void TimeManager::SetUTC(SysTime) { }

void TimeManager::AdvanceByMs(uint32_t ms) { monotonic_ms += ms; }

void TimeManager::MaybeSyncRTC(uint64_t now_us) {
    if (!rtc_ok) return;
    uint64_t interval = 6ull * 3600ull * 1000000ull;
    if (last_rtc_sync_us == 0 || now_us - last_rtc_sync_us >= interval) {
        RTC::Date d; RTC::Time t;
        if (RTC::ReadDateTime(d, t)) {
            uint32_t u = to_unix_s(d.year, d.mon, d.dom, t.h, t.m, t.s);
            int32_t now_s = (int32_t)boot_utc_s + ntp_offset_s + (int32_t)(MonoMs() / 1000u);
            int32_t delta = (int32_t)u - now_s;
            int32_t adj = delta / 8;
            boot_utc_s = (uint32_t)((int32_t)boot_utc_s + adj);
            last_rtc_sync_us = now_us;
        }
    }
}

// the clock is counted from ticks, and a pause of the whole machine (a paused
// vm, a long firmware stall, a count that drifts) leaves it behind. the cmos
// clock kept running: compare how far both moved since the last base. only the
// distance is used, so an rtc set to local time, or a time from the network,
// stays as it is. called every 10 s from the timekeeper.
void TimeManager::WatchRTC() {
    static uint32_t s_rtc = 0, s_mono = 0;
    static int32_t s_last = 0;
    static uint32_t s_gen = 0;
    if (!rtc_ok || Stress::g_warp) return;   // jumped clocks are ahead of it on purpose
    RTC::Date d; RTC::Time t;
    if (!RTC::ReadDateTime(d, t)) return;
    uint32_t rtc = to_unix_s(d.year, d.mon, d.dom, t.h, t.m, t.s), mono = MonoMs() / 1000u;
    uint32_t gen = __atomic_load_n(&clock_sets, __ATOMIC_RELAXED);
    if (!s_rtc || gen != s_gen) { s_rtc = rtc; s_mono = mono; s_gen = gen; s_last = 0; return; }
    int32_t behind = (int32_t)(rtc - s_rtc) - (int32_t)(mono - s_mono);
    bool off = behind > 3 || behind < -3;
    // a torn cmos read is wrong once, a real gap is there again 10 s later
    int32_t dd = behind - s_last;
    if (off && s_last && dd >= -2 && dd <= 2) {
        StepRealtimeSeconds(behind);
        SerialLogger::Log("[time] clock stepped by "); SerialLogger::LogDec(behind);
        SerialLogger::Log(" s to follow the hardware clock\r\n");
        Graphics::MarkUIDirty();   // the menu bar clock is redrawn now, not at its next minute
        s_last = 0;
        return;
    }
    s_last = off ? behind : 0;
}

void TimeManager::ApplyNTPSeconds(uint32_t utc_s) {
    uint32_t now_s = boot_utc_s + (MonoMs() / 1000u);
    int32_t diff = (int32_t)utc_s - (int32_t)now_s;
    ntp_offset_s = diff;
    __atomic_add_fetch(&clock_sets, 1u, __ATOMIC_RELAXED);   // WatchRTC takes a new base
}

void TimeManager::StepRealtimeSeconds(int32_t delta_s) {
    __atomic_add_fetch(&ntp_offset_s, delta_s, __ATOMIC_RELEASE);   // read lock-free by the vdso tick
    __atomic_add_fetch(&clock_sets, 1u, __ATOMIC_RELAXED);
}

void TimeManager::SetAllowAdjust(bool en) { allow_adjust = en; }

static inline bool leap(uint16_t y) { return ((y % 4) == 0 && (y % 100) != 0) || ((y % 400) == 0); }
static inline uint16_t mdays(uint16_t y, uint8_t m) {
    static const uint8_t t[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
    if (m == 2) return (uint16_t)(t[1] + (leap(y) ? 1 : 0));
    return t[m-1];
}

uint32_t TimeManager::to_unix_s(uint16_t year, uint8_t mon, uint8_t dom, uint8_t h, uint8_t m, uint8_t s) {
    uint32_t days = 0;
    for (uint16_t y = 1970; y < year; y++) days += (leap(y) ? 366u : 365u);
    for (uint8_t mm = 1; mm < mon; mm++) days += mdays(year, mm);
    days += (uint32_t)(dom - 1);
    uint32_t secs = days * 86400u + (uint32_t)h * 3600u + (uint32_t)m * 60u + (uint32_t)s;
    return secs;
}

DateTime TimeManager::breakdown_s(uint32_t secs) {
    uint32_t days = secs / 86400u;
    uint32_t rem = secs % 86400u;
    uint16_t year = 1970;
    while (true) { uint16_t dpy = (uint16_t)(leap(year) ? 366 : 365); if (days >= (uint32_t)dpy) { days -= (uint32_t)dpy; year++; } else break; }
    uint8_t mon = 1;
    while (true) { uint16_t dm = mdays(year, mon); if (days >= (uint32_t)dm) { days -= (uint32_t)dm; mon++; } else break; }
    uint8_t dom = (uint8_t)(days + 1);
    uint8_t h = (uint8_t)(rem / 3600u); rem %= 3600u;
    uint8_t mi = (uint8_t)(rem / 60u); rem %= 60u;
    uint8_t se = (uint8_t)rem;
    uint32_t days_since_epoch = secs / 86400u;
    uint8_t dow = (uint8_t)(((days_since_epoch + 4u) % 7u));
    dow = (uint8_t)(dow == 0 ? 7 : dow);
    DateTime dt; dt.year = year; dt.mon = mon; dt.dom = dom; dt.dow = dow; dt.h = h; dt.m = mi; dt.s = se; return dt;
}
