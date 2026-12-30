//  kurono os - the clock the Settings page shows
//
//  settings_mod_system.cpp is compiled twice: once into the kernel and once
//  into the ring-3 Settings app, which may not touch a kernel global. This is
//  the little interface the page uses for every clock question, so the same
//  page source works in both builds: clock_ui_kernel.cpp answers from
//  TimeManager, and the ring-3 Settings app implements it in
//  kui/ring3/kui_r3_settings.cpp over the settings service. The zone list itself
//  is the embedded table (TzDb) in both, so only live state goes over the wire.
#pragma once
#include <stdint.h>

namespace ClockUI {
    // the real zone in force ("America/Denver"), or "" for a manual offset.
    const char* Zone();
    // the zone list, in table order; the picker's search mirrors TzDb.
    int Count();
    const char* NameAt(int i);
    int FindLike(const char* text, int from);
    // what zone i reads right now (offset, summer-time flag, abbreviation).
    bool Describe(int i, int32_t* offset, bool* dst, const char** abbr);
    // apply a real zone; false when the name is not in the table.
    bool SetZone(const char* name);
    // the manual fallback: minutes east of UTC and the summer-time box.
    int  ManualMinutes();
    bool ManualDst();
    void SetManual(int minutes, bool dst);
    // the local time as the desktop shows it ("03:02"), the offset in force,
    // the summer-time flag and the abbreviation.
    int64_t LocalSeconds();   // the wall clock as seconds since 1970
    void Now(char* hhmm, int cap, int32_t* offset, bool* dst, const char** abbr);
}

// end of file.
