#pragma once
#include "types.h"

struct SysTime { uint64_t us; };
struct DateTime { uint16_t year; uint8_t mon; uint8_t dom; uint8_t dow; uint8_t h; uint8_t m; uint8_t s; };

class TimeManager {
public:
    static void SelectPIT(uint32_t hz);
    static void Init();
    static void SetTimezoneMinutes(int32_t minutes);
    static void EnableDST(bool on);
    static SysTime NowUTC();
    static SysTime NowLocal();
    static DateTime NowUTCDateTime();
    static DateTime NowLocalDateTime();
    static void AdjustUTC(int64_t delta_us);
    static void SetUTC(SysTime t);
    static void AdvanceByMs(uint32_t ms);
    static void MaybeSyncRTC(uint64_t now_us);
    static void ApplyNTPSeconds(uint32_t utc_s);
    static void WatchRTC();   // after a pause of the machine, catch up with the cmos clock
    static void SetAllowAdjust(bool en);

    // real time zones
    // pick a zone by its IANA name ("America/Denver"). false when the table
    // is not loaded or the name is not in it, and then nothing changes. an
    // empty name or "Manual" selects the old fixed offset.
    static bool SetZone(const char* name);
    // the zone in force: "" when the clock is on a manual UTC offset
    static const char* Zone();
    static bool ZoneExists(const char* name);
    static int  ZoneCount();
    static const char* ZoneNameAt(int i);
    // the local answer at a utc instant (zone offsets, abbreviation, is-DST).
    // true when a real zone is in force; when it is not, `offset` gets the
    // manual offset (+ an hour if summer time is ticked) and `abbr` is "UTC"
    // or "LOCAL", so callers can always ask.
    static bool LocalAtUTC(SysTime utc, int32_t* offset, bool* dst, const char** abbr);
    // utc unix second -> local wall-clock unix second (the wall clock read as
    // if it were UTC). this is what NowLocalDateTime breaks down.
    static int64_t ToLocal(int64_t utc_s);
    static int64_t ToUTC(int64_t local_s);       // the inverse

    // realtime base in whole seconds (boot RTC epoch + ntp offset), WITHOUT the
    // sub-second PIT port read - cheap + irq-safe for the vdso time-page tick.
    // callers add the monotonic uptime seconds.
    static uint64_t RealtimeBaseSeconds();
    // network time: move the realtime base by delta_s (the monotonic clock is
    // untouched).
    static void StepRealtimeSeconds(int32_t delta_s);
    // rebuild /usr/share/zoneinfo + /etc/localtime from the zone in force, so
    // the Linux side agrees with the clock. called on SetZone and at boot.
    static void SyncKlsZone();
private:
    static uint32_t boot_utc_s;
    static uint32_t monotonic_ms;   // counted, only until the tsc clock is up
    static uint32_t MonoMs();
    static uint32_t pit_hz;
    static int32_t tz_minutes;
    static bool dst_on;
    static int32_t ntp_offset_s;
    static bool rtc_ok;
    static bool battery_ok;
    static bool allow_adjust;
    static uint64_t last_rtc_sync_us;
    static char zone_name[40];
    static int  zone_index;
    static uint32_t to_unix_s(uint16_t year, uint8_t mon, uint8_t dom, uint8_t h, uint8_t m, uint8_t s);
    static DateTime breakdown_s(uint32_t secs);
};

// convenience alias - many modules use time::getticks()
struct Time {
    static inline uint32_t GetTicks() {
        return (uint32_t)(TimeManager::NowUTC().us / 1000u);
    }
};
