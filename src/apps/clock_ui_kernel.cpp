//  kurono os - the clock the Settings page shows, in the kernel
//
//  the kernel build of clock_ui.h: everything comes straight from TimeManager
//  and the embedded zone table.
#include "clock_ui.h"
#include "../kernel/time.h"
#include "../system/ui_config.h"
#include "../kernel/tz.h"

namespace ClockUI {

const char* Zone() { return TimeManager::Zone(); }

int Count() { return TimeManager::ZoneCount(); }
const char* NameAt(int i) { return TimeManager::ZoneNameAt(i); }
int FindLike(const char* text, int from) { return TzDb::FindZoneLike(text, from); }

bool Describe(int i, int32_t* offset, bool* dst, const char** abbr) {
    TzResult r;
    if (!TzDb::LocalFromUtc(i, (int64_t)(TimeManager::NowUTC().us / 1000000ull), &r)) return false;
    if (offset) *offset = r.offset;
    if (dst) *dst = r.dst;
    if (abbr) *abbr = r.abbr;
    return true;
}

bool SetZone(const char* name) { return TimeManager::SetZone(name); }

int  ManualMinutes() { return UIConfig::Int("clock.tz_minutes", 0); }
bool ManualDst() { return UIConfig::Bool("clock.dst", false); }

void SetManual(int minutes, bool dst) {
    TimeManager::SetZone("");
    TimeManager::SetTimezoneMinutes(minutes);
    TimeManager::EnableDST(dst);
    UIConfig::SetInt("clock.tz_minutes", minutes, true);
    UIConfig::Set("clock.dst", dst ? "1" : "0", true);
    UIConfig::Set("clock.tz", "", true);
    TimeManager::SyncKlsZone();
}

int64_t LocalSeconds() {
    int32_t off = 0; bool dst = false; const char* ab = "";
    TimeManager::LocalAtUTC(TimeManager::NowUTC(), &off, &dst, &ab);
    return (int64_t)(TimeManager::NowUTC().us / 1000000ull) + off;
}

void Now(char* hhmm, int cap, int32_t* offset, bool* dst, const char** abbr) {
    TimeManager::LocalAtUTC(TimeManager::NowUTC(), offset, dst, abbr);
    DateTime lt = TimeManager::NowLocalDateTime();
    if (hhmm && cap > 5) {
        hhmm[0] = (char)('0' + (lt.h / 10)); hhmm[1] = (char)('0' + lt.h % 10);
        hhmm[2] = ':';
        hhmm[3] = (char)('0' + (lt.m / 10)); hhmm[4] = (char)('0' + lt.m % 10);
        hhmm[5] = 0;
    }
}

}  // namespace ClockUI

// end of file.
