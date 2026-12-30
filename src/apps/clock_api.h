// kurono os, clock app API shared by both builds. The clock app source is the same in the kernel and
// as the ring-3 program. Everything that is not drawing goes through this header: alarms, timers, the
// world clock and the ringing state. The structs are plain and fixed width, so both builds share one
// layout. The kernel build defines ClockApi in system/alarm_service.cpp.
#pragma once
#include <stdint.h>

#define CLOCK_MAX_ALARMS 32
#define CLOCK_MAX_TIMERS 16
#define CLOCK_MAX_CITIES 12
#define CLOCK_LABEL_CAP  32

#define CLOCK_SNAPSHOT_MAGIC   0x434C4B53u   // "CLKS"
#define CLOCK_SNAPSHOT_VERSION 1u
#define CLOCK_SNAPSHOT_PATH    "/system/run/clock/state"

namespace ClockApi {

// list capacities. The app sizes its lists with these.
const int MAX_ALARMS = CLOCK_MAX_ALARMS;
const int MAX_TIMERS = CLOCK_MAX_TIMERS;
const int MAX_CITIES = CLOCK_MAX_CITIES;

enum RingKind { RING_NONE = 0, RING_ALARM = 1, RING_TIMER = 2 };
enum TimerState { TIMER_FREE = 0, TIMER_RUNNING = 1, TIMER_PAUSED = 2, TIMER_RINGING = 3 };

// local time as the desktop shows it. utc_s/local_s are unix seconds.
struct NowInfo {
    int32_t utc_s;
    int32_t local_s;
    int32_t offset_s;      // local - utc, seconds (the offset in force now)
    uint8_t dst;
    uint8_t h24;           // ui.conf clock.24h: 1 = 24-hour display
    uint8_t wday;          // 1 = Monday .. 7 = Sunday
    uint8_t h, m, s;
};

struct Alarm {
    int32_t id;
    uint8_t enabled;
    uint8_t h, m;          // local wall clock
    uint8_t mask;          // bit0 Mon .. bit6 Sun; 0 = once
    uint8_t tone;          // 0..2
    uint8_t snooze_min;    // 1..60, 0 means 9
    int32_t once_utc_s;    // filled/used when mask == 0
    int32_t next_fire_utc; // read-only, filled by AlarmList
    char    label[CLOCK_LABEL_CAP];
};

struct TimerInfo {
    int32_t id;
    int32_t total_ms;
    int32_t remaining_ms;  // while running/paused; 0 while ringing
    uint8_t state;         // TimerState
    uint8_t tone;
    char    label[CLOCK_LABEL_CAP];
};

struct WorldCity {
    int32_t offset_min;    // minutes east of UTC
    uint8_t dst;           // the summer-time box
    uint8_t used;
    char    name[CLOCK_LABEL_CAP];
};

struct RingState {
    int32_t ringing;       // 0/1
    int32_t kind;          // RingKind
    int32_t id;            // scheduled item id
    int32_t since_utc;     // when the current ring began
    int32_t count;         // items waiting in the ring (>= 1 while ringing)
    char    label[CLOCK_LABEL_CAP];
};

// the binary state file the kernel service writes and ring 3 reads. no
// pointers, no padding surprises: both ends compile this header. (clock-ds)
struct ClockSnapshot {
    uint32_t magic;
    uint32_t version;
    uint32_t seq;
    int32_t  offset_s;
    uint8_t  dst;
    uint8_t  h24;          // ui.conf clock.24h (1 = 24-hour display)
    uint8_t  pad0[2];
    int32_t  alarm_count;
    Alarm    alarms[CLOCK_MAX_ALARMS];
    int32_t  timer_count;
    TimerInfo timers[CLOCK_MAX_TIMERS];
    int32_t  city_count;
    WorldCity cities[CLOCK_MAX_CITIES];
    RingState ring;
};

// now, in local time (kernel: TimeManager; ring 3: CLOCK_REALTIME + the
// snapshot's offset).
bool Now(NowInfo* out);

// alarms, newest fields filled by the service. Add returns an accepted id >= 0
// (the real id appears in the next snapshot/refresh, usually the next tick).
int  AlarmList(Alarm* out, int max);
int  AlarmAdd(const Alarm* a);
bool AlarmUpdate(const Alarm* a);      // matches on a->id
bool AlarmRemove(int id);
bool AlarmEnable(int id, bool on);

// timers
int  TimerList(TimerInfo* out, int max);
int  TimerAdd(const char* label, int32_t total_ms, int tone);
bool TimerPause(int id);
bool TimerResume(int id);
bool TimerRemove(int id);

// world clock: the stored list plus the built-in catalog (same table in both
// builds, so an add sends name + offset; the app can show the catalog offline).
int  WorldList(WorldCity* out, int max);
int  WorldAdd(const char* name, int32_t offset_min, bool dst);
bool WorldRemove(int index);
bool WorldSetDst(int index, bool dst);
int  WorldCatalogCount();
const char* WorldCatalogName(int i);
int  WorldCatalogOffset(int i);

// ringing state and its two buttons. Snooze re-arms the alarm at now +
// snooze_min (a timer snoozes for 5 minutes); Dismiss drops the current item
// and the next queued one, if any, becomes current.
bool Ring(RingState* out);
bool Snooze();
bool Dismiss();

// the three ring tones. only the index is exchanged; the app names them.
int ToneCount();

// the built-in city list, the same table compiled into both builds. (clock-ds)
struct ClockCityDef { const char* name; int16_t offset_min; };
inline const ClockCityDef* ClockCatalog(int* count) {
    static const ClockCityDef kCities[] = {
        { "UTC",                 0 },
        { "London",              0 }, { "Dublin",              0 }, { "Lisbon",              0 },
        { "Paris",              60 }, { "Berlin",             60 }, { "Madrid",             60 },
        { "Rome",               60 }, { "Amsterdam",          60 },
        { "Athens",            120 }, { "Helsinki",          120 }, { "Moscow",            180 },
        { "Dubai",             240 }, { "Karachi",           300 }, { "Kolkata",           330 },
        { "Bangkok",           420 }, { "Beijing",           480 }, { "Tokyo",             540 },
        { "Sydney",            600 }, { "Auckland",          720 },
        { "Honolulu",         -600 }, { "Anchorage",        -540 },
        { "Los Angeles",      -480 }, { "Denver",           -420 }, { "Chicago",          -360 },
        { "New York",         -300 }, { "Halifax",          -240 }, { "Sao Paulo",        -180 },
    };
    if (count) *count = (int)(sizeof(kCities) / sizeof(kCities[0]));
    return kCities;
}
inline int WorldCatalogCount() { int n = 0; ClockCatalog(&n); return n; }
inline const char* WorldCatalogName(int i) {
    int n = 0; const ClockCityDef* c = ClockCatalog(&n);
    return (i >= 0 && i < n) ? c[i].name : "";
}
inline int WorldCatalogOffset(int i) {
    int n = 0; const ClockCityDef* c = ClockCatalog(&n);
    return (i >= 0 && i < n) ? c[i].offset_min : 0;
}

}  // namespace ClockApi

// kernel builds get the definitions from system/alarm_service.cpp. (clock-ds)
#if defined(KUI_BACKEND_WAYLAND)
#include "../kui/kui.h"
#include "../system/settings_proto.h"
#include <sys/socket.h>
#include <sys/un.h>
#include <poll.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>

namespace ClockApi {

// ring-3 client: settings-service actions + the kernel snapshot

inline void cl_copy(char* d, const char* s, int cap) {
    int i = 0;
    if (s) { while (s[i] && i < cap - 1) { d[i] = s[i]; i++; } }
    d[i] = 0;
}

inline uint32_t cl_ms() {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
}

// one cached copy of the kernel snapshot per process; reads are a single small
// file read at most every 250 ms, and every action drops the cache so the next
// *List sees the change the action just made. (clock-ds)
struct ClCache { ClockSnapshot s; uint32_t at; bool loaded; };
inline ClCache& cl_cache() { static ClCache c = {}; return c; }
inline void cl_invalidate() { cl_cache().at = 0; cl_cache().loaded = false; }

inline bool cl_rpc(const char* action, const char* key, const char* val,
                   int32_t ival, uint32_t uval, const int32_t* a, const int32_t* b = nullptr) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return false;
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, KSS_PATH, sizeof(sa.sun_path) - 1);
    if (connect(fd, (struct sockaddr*)&sa, sizeof(sa)) < 0) { close(fd); return false; }
    KssReq r;
    memset(&r, 0, sizeof(r));
    r.magic = KSS_MAGIC;
    r.kind = KSS_ACTION;
    cl_copy(r.action, action, KSS_KEY_MAX);
    if (key) cl_copy(r.key, key, KSS_KEY_MAX);
    if (val) cl_copy(r.val, val, KSS_VAL_MAX);
    r.ival = ival;
    r.uval = uval;
    if (a) for (int i = 0; i < 4; i++) r.a[i] = a[i];
    if (b) for (int i = 0; i < 4; i++) r.b[i] = b[i];
    const uint8_t* p = (const uint8_t*)&r;
    int left = (int)sizeof(r);
    while (left > 0) {
        ssize_t n = send(fd, p, (size_t)left, MSG_NOSIGNAL);
        if (n < 0) { if (errno == EINTR) continue; close(fd); return false; }
        p += n; left -= (int)n;
    }
    struct pollfd pf = { fd, POLLIN, 0 };
    if (poll(&pf, 1, 1500) <= 0) { close(fd); return false; }
    KssReply rep;
    uint8_t* q = (uint8_t*)&rep;
    int need = (int)sizeof(rep), got = 0;
    while (got < need) {
        ssize_t n = recv(fd, q + got, (size_t)(need - got), 0);
        if (n <= 0) { if (n < 0 && errno == EINTR) continue; break; }
        got += (int)n;
    }
    close(fd);
    cl_invalidate();
    return got == need && rep.magic == KSS_REPLY_MAGIC && rep.ok != 0;
}

inline const ClockSnapshot& snap() {
    ClCache& c = cl_cache();
    uint32_t now = cl_ms();
    if (c.loaded && now - c.at < 250u) return c.s;
    c.loaded = true;
    c.at = now;
    ClockSnapshot tmp;
    memset(&tmp, 0, sizeof(tmp));
    int n = kui::Fs::ReadFile(CLOCK_SNAPSHOT_PATH, &tmp, (int)sizeof(tmp));
    if (n == (int)sizeof(tmp) && tmp.magic == CLOCK_SNAPSHOT_MAGIC &&
        tmp.version == CLOCK_SNAPSHOT_VERSION) {
        c.s = tmp;
    } else {
        memset(&c.s, 0, sizeof(c.s));
        c.s.magic = CLOCK_SNAPSHOT_MAGIC;
        c.s.version = CLOCK_SNAPSHOT_VERSION;
    }
    return c.s;
}

inline bool Now(NowInfo* out) {
    if (!out) return false;
    const ClockSnapshot& s = snap();
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) return false;
    int64_t utc = (int64_t)ts.tv_sec;
    int64_t local = utc + s.offset_s;
    // local seconds -> wall clock. avoids needing the kernel's breakdown here.
    int64_t days = local / 86400, rem = local % 86400;
    if (rem < 0) { rem += 86400; days -= 1; }
    int wd = (int)((days + 4) % 7);
    if (wd < 0) wd += 7;
    if (wd == 0) wd = 7;
    out->utc_s = (int32_t)utc;
    out->local_s = (int32_t)local;
    out->offset_s = s.offset_s;
    out->dst = s.dst;
    out->h24 = s.h24;
    out->wday = (uint8_t)wd;
    out->h = (uint8_t)(rem / 3600);
    out->m = (uint8_t)((rem % 3600) / 60);
    out->s = (uint8_t)(rem % 60);
    return true;
}

inline int AlarmList(Alarm* out, int max) {
    const ClockSnapshot& s = snap();
    int n = s.alarm_count;
    if (n < 0) n = 0;
    if (n > CLOCK_MAX_ALARMS) n = CLOCK_MAX_ALARMS;
    if (n > max) n = max;
    for (int i = 0; i < n; i++) out[i] = s.alarms[i];
    return n;
}

inline int AlarmAdd(const Alarm* a) {
    if (!a) return -1;
    int32_t av[4] = { a->h, a->m, a->mask, a->tone };
    int32_t bv[4] = { a->enabled ? 1 : 0, a->snooze_min ? a->snooze_min : 9, a->once_utc_s, 0 };
    return cl_rpc("clock.alarm.add", a->label, nullptr, 0, 0, av, bv) ? 0 : -1;
}

inline bool AlarmUpdate(const Alarm* a) {
    if (!a) return false;
    int32_t av[4] = { a->h, a->m, a->mask, a->tone };
    int32_t bv[4] = { a->enabled ? 1 : 0, a->snooze_min ? a->snooze_min : 9, a->once_utc_s, 0 };
    return cl_rpc("clock.alarm.update", a->label, nullptr, a->id, 0, av, bv);
}

inline bool AlarmRemove(int id) { return cl_rpc("clock.alarm.del", nullptr, nullptr, id, 0, nullptr); }
inline bool AlarmEnable(int id, bool on) { return cl_rpc("clock.alarm.enable", nullptr, nullptr, id, on ? 1u : 0u, nullptr); }

inline int TimerList(TimerInfo* out, int max) {
    const ClockSnapshot& s = snap();
    int n = s.timer_count;
    if (n < 0) n = 0;
    if (n > CLOCK_MAX_TIMERS) n = CLOCK_MAX_TIMERS;
    if (n > max) n = max;
    for (int i = 0; i < n; i++) out[i] = s.timers[i];
    return n;
}

inline int TimerAdd(const char* label, int32_t total_ms, int tone) {
    return cl_rpc("clock.timer.add", label ? label : "", nullptr, total_ms, (uint32_t)tone, nullptr) ? 0 : -1;
}
inline bool TimerPause(int id) { return cl_rpc("clock.timer.pause", nullptr, nullptr, id, 0, nullptr); }
inline bool TimerResume(int id) { return cl_rpc("clock.timer.resume", nullptr, nullptr, id, 0, nullptr); }
inline bool TimerRemove(int id) { return cl_rpc("clock.timer.del", nullptr, nullptr, id, 0, nullptr); }

inline int WorldList(WorldCity* out, int max) {
    const ClockSnapshot& s = snap();
    int n = s.city_count;
    if (n < 0) n = 0;
    if (n > CLOCK_MAX_CITIES) n = CLOCK_MAX_CITIES;
    if (n > max) n = max;
    for (int i = 0; i < n; i++) out[i] = s.cities[i];
    return n;
}
inline int WorldAdd(const char* name, int32_t offset_min, bool dst) {
    return cl_rpc("clock.world.add", name ? name : "", nullptr, offset_min, dst ? 1u : 0u, nullptr) ? 0 : -1;
}
inline bool WorldRemove(int index) { return cl_rpc("clock.world.del", nullptr, nullptr, index, 0, nullptr); }
inline bool WorldSetDst(int index, bool dst) { return cl_rpc("clock.world.dst", nullptr, nullptr, index, dst ? 1u : 0u, nullptr); }

inline bool Ring(RingState* out) {
    const ClockSnapshot& s = snap();
    if (out) *out = s.ring;
    return s.ring.ringing != 0;
}
inline bool Snooze() { return cl_rpc("clock.ring.snooze", nullptr, nullptr, 0, 0, nullptr); }
inline bool Dismiss() { return cl_rpc("clock.ring.dismiss", nullptr, nullptr, 0, 0, nullptr); }
inline int ToneCount() { return 3; }

}  // namespace ClockApi
#endif  // KUI_BACKEND_WAYLAND

// end (clock-ds)
