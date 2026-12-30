// kurono os - clock service: alarms, timers, world clock, ringing. One short irq-safe spinlock
// (g_lock) covers the arrays, the ring queue and the snooze queue. Nothing that can block (tone,
// notification, file write) runs while it is held. Those calls happen after the data is copied out.
#include "alarm_service.h"
#include "../apps/clock_api.h"
#include "../apps/clock_ring.h"
#include "../kernel/time.h"
#include "../drivers/timer.h"
#include "../drivers/serial.h"
#include "../drivers/audio_server.h"
#include "../ui/notification.h"
#include "../fs/kvfs.h"
#include "../system/ui_config.h"
#include "../proc/spinlock.h"
#include "../proc/scheduler.h"
#include "../system/settings_proto.h"

namespace {

const char* const kStorePath = "/home/user/.config/kurono/clock.conf";
const char* const kStoreDir  = "/home/user/.config/kurono";

const uint32_t kStoreMagic   = 0x434C4B54u;   // "CLKT"
const uint32_t kStoreVersion = 1u;

const uint32_t kRingTimeoutMs = 10u * 60u * 1000u;   // stop after 10 min
const uint32_t kCoreMs        = 100u;                 // service cadence
const uint32_t kSaveMs        = 600000u;              // last_seen heartbeat
// this keeps an idle desktop from writing clock.conf and running the saver over and over.
const uint32_t kSnapMs        = 1000u;                // state file refresh

const int kRingQMax = CLOCK_MAX_ALARMS + CLOCK_MAX_TIMERS;
const int kSnoozeMax = CLOCK_MAX_ALARMS + CLOCK_MAX_TIMERS;

struct RingItem {
    uint8_t kind;      // ClockApi::RingKind
    uint8_t tone;
    int32_t id;
    int32_t since;     // utc seconds
    char    label[CLOCK_LABEL_CAP];
};

struct SnoozeItem {
    uint8_t kind;
    uint8_t tone;
    int32_t id;
    int32_t at;        // utc seconds
    char    label[CLOCK_LABEL_CAP];
};

struct ClockStore {
    uint32_t magic;
    uint32_t version;
    int32_t  last_seen_utc;
    int32_t  next_alarm_id;
    int32_t  next_timer_id;
    int32_t  alarm_count;
    int32_t  timer_count;
    int32_t  city_count;
    ClockApi::Alarm     alarms[CLOCK_MAX_ALARMS];
    ClockApi::TimerInfo timers[CLOCK_MAX_TIMERS];
    ClockApi::WorldCity cities[CLOCK_MAX_CITIES];
};

// state
ClockApi::Alarm     g_alarms[CLOCK_MAX_ALARMS];
int                 g_alarm_n = 0;
ClockApi::TimerInfo g_timers[CLOCK_MAX_TIMERS];
int                 g_timer_n = 0;
ClockApi::WorldCity g_cities[CLOCK_MAX_CITIES];
int                 g_city_n = 0;
int32_t             g_next_alarm_id = 1;
int32_t             g_next_timer_id = 1;
int32_t             g_last_seen = 0;
uint32_t            g_saved_gen = 0;      // data generation written to clock.conf
int32_t             g_saved_seen = 0;     // last_seen_utc written with it

RingItem   g_ringq[kRingQMax];
int        g_ring_n = 0;
SnoozeItem g_snooze[kSnoozeMax];
int        g_snooze_n = 0;

Spinlock g_lock;
bool     g_inited = false;
bool     g_dirty = true;
uint32_t g_seq = 0;
uint32_t g_data_gen = 1;      // bumped under g_lock on every visible/persistent change

// call with g_lock held (or from the single-threaded boot path): marks the
// state dirty and advances the generation the file writers converge on. (clock-ds)
inline void bump_locked() { g_dirty = true; __atomic_add_fetch(&g_data_gen, 1, __ATOMIC_RELEASE); }
uint32_t g_last_core_ms = 0;
uint32_t g_last_save_ms = 0;
uint32_t g_last_snap_ms = 0;
uint32_t g_ring_since_ms = 0;   // read on the gui thread, zeroed from action paths; atomic
uint32_t g_tone_next_ms = 0;
int      g_tone_phase = 0;
int32_t  g_last_offset = 0x7FFFFFFF;   // force a next-fire recompute on the first tick

// test clock: when g_test is set, now_utc()/now_ms() come from here and Tick()
// does nothing, so the self-test drives the service deterministically.
bool     g_test = false;
int32_t  g_test_utc = 0;
uint32_t g_test_ms = 0;

// tiny freestanding helpers (the kernel has no libc string)
void kzero(void* p, uint32_t n) {
    uint8_t* b = (uint8_t*)p;
    for (uint32_t i = 0; i < n; i++) b[i] = 0;
}
void kcopy(char* d, const char* s, int cap) {
    int i = 0;
    if (s) { while (s[i] && i < cap - 1) { d[i] = s[i]; i++; } }
    d[i] = 0;
}
bool keq(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

int32_t now_utc() {
    if (g_test) return g_test_utc;
    return (int32_t)(TimeManager::NowUTC().us / 1000000ull);
}
uint32_t now_ms() {
    if (g_test) return g_test_ms;
    return (uint32_t)Timer::GetRealMs64();
}

// local offset in force at utc (seconds east). *dst gets the summer-time flag.
int32_t offset_at(int32_t utc, bool* dst) {
    SysTime t;
    t.us = (uint64_t)((int64_t)utc * 1000000ll);
    int32_t off = 0;
    bool d = false;
    const char* abbr = "";
    TimeManager::LocalAtUTC(t, &off, &d, &abbr);
    if (dst) *dst = d;
    return off;
}

// days since 1970-01-01 -> 1 = Monday .. 7 = Sunday (kernel DateTime::dow rule)
int weekday_of_day(int64_t day) {
    int wd = (int)((day + 4) % 7);
    if (wd < 0) wd += 7;
    if (wd == 0) wd = 7;
    return wd;
}

// the next utc second an alarm should fire at, or 0 when it cannot.
int32_t next_fire_for(const ClockApi::Alarm& a, int32_t nowu) {
    if (!a.enabled) return 0;
    if (a.mask == 0) {
        if (a.once_utc_s > nowu) return a.once_utc_s;
        return 0;
    }
    bool d = false;
    int32_t off = offset_at(nowu, &d);
    int64_t local_now = (int64_t)nowu + off;
    int64_t day0 = local_now / 86400;
    if (local_now < 0 && (local_now % 86400) != 0) day0--;
    for (int i = 0; i < 8; i++) {
        int64_t day = day0 + i;
        int wd = weekday_of_day(day);
        if (!(a.mask & (uint8_t)(1u << (wd - 1)))) continue;
        int64_t local_s = day * 86400 + (int64_t)a.h * 3600 + (int64_t)a.m * 60;
        if (local_s <= local_now) continue;
        int64_t utc = TimeManager::ToUTC(local_s);
        if (utc <= nowu) continue;
        return (int32_t)utc;
    }
    return 0;
}

// the next occurrence of a local h:m as a utc second, for a "once" alarm.
int32_t once_from_hm(int h, int m, int32_t nowu) {
    bool d = false;
    int32_t off = offset_at(nowu, &d);
    int64_t local_now = (int64_t)nowu + off;
    int64_t day0 = local_now / 86400;
    if (local_now < 0 && (local_now % 86400) != 0) day0--;
    for (int i = 0; i < 3; i++) {
        int64_t local_s = (day0 + i) * 86400 + (int64_t)h * 3600 + (int64_t)m * 60;
        if (local_s <= local_now) continue;
        int64_t utc = TimeManager::ToUTC(local_s);
        if (utc > nowu) return (int32_t)utc;
    }
    return 0;
}

int find_alarm(int32_t id) {
    for (int i = 0; i < g_alarm_n; i++) if (g_alarms[i].id == id) return i;
    return -1;
}
int find_timer(int32_t id) {
    for (int i = 0; i < g_timer_n; i++) if (g_timers[i].id == id) return i;
    return -1;
}

void remove_timer_at(int i) {
    if (i < 0 || i >= g_timer_n) return;
    for (int j = i; j < g_timer_n - 1; j++) g_timers[j] = g_timers[j + 1];
    g_timer_n--;
    kzero(&g_timers[g_timer_n], (uint32_t)sizeof(g_timers[0]));
}

void push_ring(int kind, int32_t id, const char* label, uint8_t tone, int32_t nowu) {
    if (g_ring_n >= kRingQMax) return;
    bool was_empty = (g_ring_n == 0);
    RingItem& r = g_ringq[g_ring_n++];
    kzero(&r, (uint32_t)sizeof(r));
    r.kind = (uint8_t)kind;
    r.id = id;
    r.tone = tone;
    r.since = nowu;
    kcopy(r.label, label, CLOCK_LABEL_CAP);
    if (was_empty) __atomic_store_n(&g_ring_since_ms, 0, __ATOMIC_RELAXED);   // start the tone/timeout
}

void pop_ring_front() {
    if (g_ring_n <= 0) return;
    for (int i = 0; i < g_ring_n - 1; i++) g_ringq[i] = g_ringq[i + 1];
    g_ring_n--;
    kzero(&g_ringq[g_ring_n], (uint32_t)sizeof(g_ringq[0]));
    __atomic_store_n(&g_ring_since_ms, 0, __ATOMIC_RELAXED);
}

// drop a parked snooze so a removed or switched-off alarm cannot ring later.
// call with g_lock held. (clock-ds)
void drop_snooze_locked(uint8_t kind, int32_t id) {
    for (int i = 0; i < g_snooze_n; ) {
        if (g_snooze[i].kind == kind && (id == 0 || g_snooze[i].id == id)) {
            g_snooze[i] = g_snooze[--g_snooze_n];
            kzero(&g_snooze[g_snooze_n], (uint32_t)sizeof(g_snooze[0]));
        } else {
            i++;
        }
    }
}

// persistence
// the store is written from the gui thread (tick) and from the settings-socket
// context (every clock.* action), so two writers can race. we converge instead
// of serialising file IO: copy with the generation, write, and rewrite if the
// generation moved while we were writing. the last write always reflects the
// newest state, with no lock held across KVFS. (clock-ds)
bool store_changed() {
    SpinLockGuard g(g_lock);
    if (g_saved_gen == 0 || g_saved_gen != g_data_gen) return true;
    return g_saved_seen != g_last_seen;
}

void save_store() {
    for (;;) {
        ClockStore st;
        kzero(&st, (uint32_t)sizeof(st));
        st.magic = kStoreMagic;
        st.version = kStoreVersion;
        uint32_t gen;
        {
            SpinLockGuard g(g_lock);
            gen = g_data_gen;
            st.last_seen_utc = g_last_seen;
            st.next_alarm_id = g_next_alarm_id;
            st.next_timer_id = g_next_timer_id;
            st.alarm_count = g_alarm_n;
            st.timer_count = g_timer_n;
            st.city_count = g_city_n;
            for (int i = 0; i < g_alarm_n; i++) st.alarms[i] = g_alarms[i];
            for (int i = 0; i < g_timer_n; i++) st.timers[i] = g_timers[i];
            for (int i = 0; i < g_city_n; i++) st.cities[i] = g_cities[i];
        }
        KVFS::Mkdirs(kStoreDir);
        KVFS::WriteFile(kStorePath, &st, (uint32_t)sizeof(st));
        if (__atomic_load_n(&g_data_gen, __ATOMIC_ACQUIRE) == gen) {
            SpinLockGuard g(g_lock);
            g_saved_gen = gen;
            g_saved_seen = st.last_seen_utc;
            return;
        }
    }
}

void load_store() {
    ClockStore st;
    kzero(&st, (uint32_t)sizeof(st));
    int n = KVFS::ReadFile(kStorePath, &st, (uint32_t)sizeof(st));
    if (n != (int)sizeof(st) || st.magic != kStoreMagic || st.version != kStoreVersion) return;

    SpinLockGuard g(g_lock);
    g_last_seen = st.last_seen_utc;
    g_next_alarm_id = st.next_alarm_id > 0 ? st.next_alarm_id : 1;
    g_next_timer_id = st.next_timer_id > 0 ? st.next_timer_id : 1;
    g_alarm_n = st.alarm_count;
    if (g_alarm_n < 0 || g_alarm_n > CLOCK_MAX_ALARMS) g_alarm_n = 0;
    g_timer_n = st.timer_count;
    if (g_timer_n < 0 || g_timer_n > CLOCK_MAX_TIMERS) g_timer_n = 0;
    g_city_n = st.city_count;
    if (g_city_n < 0 || g_city_n > CLOCK_MAX_CITIES) g_city_n = 0;
    for (int i = 0; i < g_alarm_n; i++) g_alarms[i] = st.alarms[i];
    for (int i = 0; i < g_timer_n; i++) {
        g_timers[i] = st.timers[i];
        // a timer that was ringing when the machine went down must not ring
        // forever at the next boot: restore it paused at zero. (clock-ds)
        if (g_timers[i].state == ClockApi::TIMER_RINGING) {
            g_timers[i].state = ClockApi::TIMER_PAUSED;
            g_timers[i].remaining_ms = 0;
        }
    }
    for (int i = 0; i < g_city_n; i++) g_cities[i] = st.cities[i];
    for (int i = 0; i < CLOCK_MAX_ALARMS; i++)
        g_alarms[i].next_fire_utc = 0;
}

// snapshot for ring 3
// like save_store(), converge on the newest generation so a slow writer cannot
// leave an older snapshot behind. (clock-ds)
void write_snapshot() {
    for (;;) {
        ClockApi::ClockSnapshot s;
        kzero(&s, (uint32_t)sizeof(s));
        int32_t nowu = now_utc();
        bool dst = false;
        int32_t off = offset_at(nowu, &dst);
        bool h24 = UIConfig::Bool("clock.24h", true);
        uint32_t gen;
        {
            SpinLockGuard g(g_lock);
            gen = g_data_gen;
            s.magic = CLOCK_SNAPSHOT_MAGIC;
            s.version = CLOCK_SNAPSHOT_VERSION;
            s.seq = g_seq++;
            s.offset_s = off;
            s.dst = dst ? 1 : 0;
            s.h24 = h24 ? 1 : 0;
            s.alarm_count = g_alarm_n;
            s.timer_count = g_timer_n;
            s.city_count = g_city_n;
            for (int i = 0; i < g_alarm_n; i++) s.alarms[i] = g_alarms[i];
            for (int i = 0; i < g_timer_n; i++) s.timers[i] = g_timers[i];
            for (int i = 0; i < g_city_n; i++) s.cities[i] = g_cities[i];
            if (g_ring_n > 0) {
                s.ring.ringing = 1;
                s.ring.kind = g_ringq[0].kind;
                s.ring.id = g_ringq[0].id;
                s.ring.since_utc = g_ringq[0].since;
                s.ring.count = g_ring_n;
                kcopy(s.ring.label, g_ringq[0].label, CLOCK_LABEL_CAP);
            }
        }
        KVFS::Mkdirs("/system/run/clock");
        KVFS::WriteFile(CLOCK_SNAPSHOT_PATH, &s, (uint32_t)sizeof(s));
        if (__atomic_load_n(&g_data_gen, __ATOMIC_ACQUIRE) == gen) return;
    }
}

// tones
// 0 Gentle (soft chime), 1 Classic (beep-beep), 2 Urgent (fast loud pulses).
// the UI names them; only the index crosses the channel. (clock-ds)
void play_tone_once(uint8_t tone) {
    switch (tone) {
    case 0: AudioServer::PlayTone(660, 500, 55); break;             // soft chime
    case 1: AudioServer::PlayTone(880, 120, 75); break;             // beep (paired below)
    default: AudioServer::PlayTone((g_tone_phase & 1) ? 1000 : 750, 110, 90); break;   // urgent
    }
}
// the gap to the next tone. Classic uses a short gap inside a pair and a long
// gap between pairs, so it reads as beep-beep ... beep-beep. (clock-ds)
uint32_t tone_gap(uint8_t tone) {
    switch (tone) {
    case 0: return 2500;
    case 1: {
        uint32_t gap = (g_tone_phase & 1) ? 1400u : 220u;
        g_tone_phase++;
        return gap;
    }
    default:
        g_tone_phase++;
        return 160;
    }
}

// keeps the tone going and enforces the 10 minute stop. called with no lock.
void ring_maintain(uint32_t nowm, int32_t nowu) {
    (void)nowu;
    uint8_t tone = 0;
    int n = 0;
    {
        SpinLockGuard g(g_lock);
        n = g_ring_n;
        if (n > 0) tone = g_ringq[0].tone;
    }
    if (n <= 0) {
        __atomic_store_n(&g_ring_since_ms, 0, __ATOMIC_RELAXED);
        g_tone_next_ms = 0;
        return;
    }
    uint32_t since = __atomic_load_n(&g_ring_since_ms, __ATOMIC_RELAXED);
    if (since == 0) {
        since = nowm ? nowm : 1u;
        __atomic_store_n(&g_ring_since_ms, since, __ATOMIC_RELAXED);
        g_tone_next_ms = nowm;
        g_tone_phase = 0;
    }
    if ((uint32_t)(nowm - since) >= kRingTimeoutMs) {
        // stop after 10 minutes: drop the front item and, for a timer, delete
        // it. an alarm stays enabled for its next occurrence. (clock-ds)
        uint8_t kind = 0;
        int32_t id = 0;
        {
            SpinLockGuard g(g_lock);
            if (g_ring_n > 0) { kind = g_ringq[0].kind; id = g_ringq[0].id; pop_ring_front(); }
            if (kind == ClockApi::RING_TIMER) remove_timer_at(find_timer(id));
            bump_locked();
        }
        __atomic_store_n(&g_ring_since_ms, 0, __ATOMIC_RELAXED);
        return;
    }
    if ((int32_t)(nowm - g_tone_next_ms) >= 0) {
        play_tone_once(tone);
        g_tone_next_ms = nowm + tone_gap(tone);
    }
}

// the core tick: timers, snoozes, due alarms
void tick_core() {
    uint32_t nowm = now_ms();
    uint32_t delta = nowm - g_last_core_ms;
    g_last_core_ms = nowm;
    if (delta > 3600000u) delta = 3600000u;
    int32_t nowu = now_utc();
    // a zone or summer-time change moves every repeating alarm's wall-clock
    // target, so recompute their next fire when the offset moves. (clock-ds)
    bool off_changed = false;
    {
        int32_t off = offset_at(nowu, nullptr);
        if (off != g_last_offset) { g_last_offset = off; off_changed = true; }
    }

    int fired_kind[8];
    char fired_label[8][CLOCK_LABEL_CAP];
    int nf = 0;
    bool need_save = false;

    {
        SpinLockGuard g(g_lock);
        if (off_changed) bump_locked();   // outlook moved: rewrite display + files

        // timers: monotonic countdown, never the wall clock
        for (int i = 0; i < g_timer_n; i++) {
            ClockApi::TimerInfo& t = g_timers[i];
            if (t.state != ClockApi::TIMER_RUNNING) continue;
            if (delta >= (uint32_t)(t.remaining_ms < 0 ? 0 : t.remaining_ms)) {
                t.remaining_ms = 0;
                t.state = ClockApi::TIMER_RINGING;
                push_ring(ClockApi::RING_TIMER, t.id, t.label, t.tone, nowu);
                if (nf < 8) {
                    fired_kind[nf] = ClockApi::RING_TIMER;
                    kcopy(fired_label[nf], t.label, CLOCK_LABEL_CAP);
                    nf++;
                }
                bump_locked();
                need_save = true;
            } else {
                t.remaining_ms -= (int32_t)delta;
            }
        }

        // snoozes
        for (int i = 0; i < g_snooze_n; ) {
            if (nowu >= g_snooze[i].at) {
                push_ring(g_snooze[i].kind, g_snooze[i].id, g_snooze[i].label,
                          g_snooze[i].tone, nowu);
                if (nf < 8) {
                    fired_kind[nf] = g_snooze[i].kind;
                    kcopy(fired_label[nf], g_snooze[i].label, CLOCK_LABEL_CAP);
                    nf++;
                }
                if (g_snooze[i].kind == ClockApi::RING_TIMER) {
                    int ti = find_timer(g_snooze[i].id);
                    if (ti >= 0) g_timers[ti].state = ClockApi::TIMER_RINGING;
                }
                g_snooze[i] = g_snooze[--g_snooze_n];
                kzero(&g_snooze[g_snooze_n], (uint32_t)sizeof(g_snooze[0]));
                bump_locked();
            } else {
                i++;
            }
        }

        // alarms
        for (int i = 0; i < g_alarm_n; i++) {
            ClockApi::Alarm& a = g_alarms[i];
            if (!a.enabled) { a.next_fire_utc = 0; continue; }
            if (a.next_fire_utc == 0) a.next_fire_utc = next_fire_for(a, nowu);
            bool due = a.next_fire_utc > 0 && nowu >= a.next_fire_utc;
            if (!due && off_changed) {   // do not move a due alarm out of reach
                a.next_fire_utc = next_fire_for(a, nowu);
                due = a.next_fire_utc > 0 && nowu >= a.next_fire_utc;
            }
            if (due) {
                push_ring(ClockApi::RING_ALARM, a.id, a.label, a.tone, nowu);
                if (nf < 8) {
                    fired_kind[nf] = ClockApi::RING_ALARM;
                    kcopy(fired_label[nf], a.label, CLOCK_LABEL_CAP);
                    nf++;
                }
                if (a.mask == 0) {
                    a.enabled = 0;      // a once alarm fires one time
                    a.once_utc_s = 0;
                    a.next_fire_utc = 0;
                } else {
                    a.next_fire_utc = next_fire_for(a, nowu);
                }
                bump_locked();
                need_save = true;
            }
        }
        g_last_seen = nowu;
    }

    for (int i = 0; i < nf; i++) {
        const char* title = fired_kind[i] == ClockApi::RING_ALARM ? "Alarm" : "Timer";
        const char* body = fired_label[i][0] ? fired_label[i] : "rings now";
        NotificationManager::PostFrom("Clock", title, body,
                                      NotificationManager::ICON_WARNING, 8000);
    }

    ring_maintain(nowm, nowu);

    if (need_save) {
        save_store();
        g_last_save_ms = nowm;
        }

    if ((uint32_t)(nowm - g_last_save_ms) >= kSaveMs) {
        g_last_save_ms = nowm;
        if (store_changed()) save_store();   // nothing changed: no disk write
    }
    if (g_dirty || (uint32_t)(nowm - g_last_snap_ms) >= kSnapMs) {
        write_snapshot();
        g_dirty = false;
        g_last_snap_ms = nowm;
    }
}

// action mutators (clock.* from the settings service and ClockApi)
int alarm_add(const ClockApi::Alarm& in) {
    ClockApi::Alarm a = in;
    if (a.h > 23 || a.m > 59 || a.mask > 0x7F) return -1;
    if (a.tone > 2) a.tone = 0;
    if (a.snooze_min == 0) a.snooze_min = 9;
    if (a.snooze_min > 60) a.snooze_min = 60;
    int32_t nowu = now_utc();
    if (a.mask == 0 && a.once_utc_s == 0) a.once_utc_s = once_from_hm(a.h, a.m, nowu);
    int32_t id = 0;
    {
        SpinLockGuard g(g_lock);
        if (g_alarm_n >= CLOCK_MAX_ALARMS) return -1;
        a.id = g_next_alarm_id++;
        a.next_fire_utc = next_fire_for(a, nowu);
        g_alarms[g_alarm_n++] = a;
        bump_locked();
        id = a.id;
    }
    save_store();
    write_snapshot();
    return id;
}

bool alarm_update(const ClockApi::Alarm& in) {
    int32_t nowu = now_utc();
    bool ok = false;
    {
        SpinLockGuard g(g_lock);
        int i = find_alarm(in.id);
        if (i >= 0) {
            ClockApi::Alarm a = in;
            if (a.h > 23) a.h = 0;
            if (a.m > 59) a.m = 0;
            a.mask &= 0x7F;
            if (a.tone > 2) a.tone = 0;
            if (a.snooze_min == 0) a.snooze_min = 9;
            if (a.snooze_min > 60) a.snooze_min = 60;
            if (a.mask == 0 && a.once_utc_s <= nowu) a.once_utc_s = once_from_hm(a.h, a.m, nowu);
            a.next_fire_utc = next_fire_for(a, nowu);
            g_alarms[i] = a;
            bump_locked();
            ok = true;
        }
    }
    if (ok) { save_store(); write_snapshot(); }
    return ok;
}

bool alarm_remove(int32_t id) {
    bool ok = false;
    {
        SpinLockGuard g(g_lock);
        int i = find_alarm(id);
        if (i >= 0) {
            for (int j = i; j < g_alarm_n - 1; j++) g_alarms[j] = g_alarms[j + 1];
            g_alarm_n--;
            kzero(&g_alarms[g_alarm_n], (uint32_t)sizeof(g_alarms[0]));
            for (int j = 0; j < g_ring_n; j++)
                if (g_ringq[j].kind == ClockApi::RING_ALARM && g_ringq[j].id == id) {
                    for (int k = j; k < g_ring_n - 1; k++) g_ringq[k] = g_ringq[k + 1];
                    g_ring_n--;
                    __atomic_store_n(&g_ring_since_ms, 0, __ATOMIC_RELAXED);
                    break;
                }
            drop_snooze_locked(ClockApi::RING_ALARM, id);
            bump_locked();
            ok = true;
        }
    }
    if (ok) { save_store(); write_snapshot(); }
    return ok;
}

bool alarm_enable(int32_t id, bool on) {
    bool ok = false;
    {
        SpinLockGuard g(g_lock);
        int i = find_alarm(id);
        if (i >= 0) {
            g_alarms[i].enabled = on ? 1 : 0;
            g_alarms[i].next_fire_utc = on ? next_fire_for(g_alarms[i], now_utc()) : 0;
            if (!on) drop_snooze_locked(ClockApi::RING_ALARM, id);
            bump_locked();
            ok = true;
        }
    }
    if (ok) { save_store(); write_snapshot(); }
    return ok;
}

int timer_add(const char* label, int32_t total_ms, int tone) {
    if (total_ms <= 0 || total_ms > 86 * 3600 * 1000) return -1;
    ClockApi::TimerInfo t;
    kzero(&t, (uint32_t)sizeof(t));
    kcopy(t.label, label, CLOCK_LABEL_CAP);
    t.total_ms = total_ms;
    t.remaining_ms = total_ms;
    t.state = ClockApi::TIMER_RUNNING;
    t.tone = (uint8_t)(tone >= 0 && tone <= 2 ? tone : 0);
    int32_t id = 0;
    {
        SpinLockGuard g(g_lock);
        if (g_timer_n >= CLOCK_MAX_TIMERS) return -1;
        t.id = g_next_timer_id++;
        g_timers[g_timer_n++] = t;
        bump_locked();
        id = t.id;
    }
    save_store();
    write_snapshot();
    return id;
}

bool timer_pause(int32_t id) {
    bool ok = false;
    {
        SpinLockGuard g(g_lock);
        int i = find_timer(id);
        if (i >= 0 && g_timers[i].state == ClockApi::TIMER_RUNNING) {
            g_timers[i].state = ClockApi::TIMER_PAUSED;
            bump_locked();
            ok = true;
        }
    }
    if (ok) { save_store(); write_snapshot(); }
    return ok;
}

bool timer_resume(int32_t id) {
    bool ok = false;
    {
        SpinLockGuard g(g_lock);
        int i = find_timer(id);
        if (i >= 0 && g_timers[i].state == ClockApi::TIMER_PAUSED) {
            if (g_timers[i].remaining_ms <= 0) g_timers[i].remaining_ms = g_timers[i].total_ms;
            g_timers[i].state = ClockApi::TIMER_RUNNING;
            bump_locked();
            ok = true;
        }
    }
    if (ok) { save_store(); write_snapshot(); }
    return ok;
}

bool timer_remove(int32_t id) {
    bool ok = false;
    {
        SpinLockGuard g(g_lock);
        int i = find_timer(id);
        if (i >= 0) {
            remove_timer_at(i);
            for (int j = 0; j < g_ring_n; j++)
                if (g_ringq[j].kind == ClockApi::RING_TIMER && g_ringq[j].id == id) {
                    for (int k = j; k < g_ring_n - 1; k++) g_ringq[k] = g_ringq[k + 1];
                    g_ring_n--;
                    __atomic_store_n(&g_ring_since_ms, 0, __ATOMIC_RELAXED);
                    break;
                }
            drop_snooze_locked(ClockApi::RING_TIMER, id);
            bump_locked();
            ok = true;
        }
    }
    if (ok) { save_store(); write_snapshot(); }
    return ok;
}

int world_add(const char* name, int32_t offset_min, bool dst) {
    if (!name || !name[0]) return -1;
    if (offset_min < -1440 || offset_min > 1440) return -1;
    int ok = -1;
    {
        SpinLockGuard g(g_lock);
        if (g_city_n < CLOCK_MAX_CITIES) {
            ClockApi::WorldCity& c = g_cities[g_city_n];
            kzero(&c, (uint32_t)sizeof(c));
            kcopy(c.name, name, CLOCK_LABEL_CAP);
            c.offset_min = offset_min;
            c.dst = dst ? 1 : 0;
            c.used = 1;
            g_city_n++;
            bump_locked();
            ok = g_city_n - 1;
        }
    }
    if (ok >= 0) { save_store(); write_snapshot(); }
    return ok;
}

bool world_remove(int index) {
    bool ok = false;
    {
        SpinLockGuard g(g_lock);
        if (index >= 0 && index < g_city_n) {
            for (int j = index; j < g_city_n - 1; j++) g_cities[j] = g_cities[j + 1];
            g_city_n--;
            kzero(&g_cities[g_city_n], (uint32_t)sizeof(g_cities[0]));
            bump_locked();
            ok = true;
        }
    }
    if (ok) { save_store(); write_snapshot(); }
    return ok;
}

bool world_set_dst(int index, bool dst) {
    bool ok = false;
    {
        SpinLockGuard g(g_lock);
        if (index >= 0 && index < g_city_n) {
            g_cities[index].dst = dst ? 1 : 0;
            bump_locked();
            ok = true;
        }
    }
    if (ok) { save_store(); write_snapshot(); }
    return ok;
}

bool do_dismiss() {
    uint8_t kind = 0;
    int32_t id = 0;
    bool ok = false;
    {
        SpinLockGuard g(g_lock);
        if (g_ring_n > 0) {
            kind = g_ringq[0].kind;
            id = g_ringq[0].id;
            pop_ring_front();
            if (kind == ClockApi::RING_TIMER) remove_timer_at(find_timer(id));
            bump_locked();
            ok = true;
        }
    }
    if (ok) { save_store(); write_snapshot(); }
    return ok;
}

bool do_snooze() {
    int32_t nowu = now_utc();
    bool ok = false;
    {
        SpinLockGuard g(g_lock);
        if (g_ring_n > 0) {
            const uint8_t kind = g_ringq[0].kind;
            const int32_t id = g_ringq[0].id;
            const uint8_t tone = g_ringq[0].tone;
            char label[CLOCK_LABEL_CAP];
            kcopy(label, g_ringq[0].label, CLOCK_LABEL_CAP);
            if (kind == ClockApi::RING_TIMER) {
                // a timer snoozes by restarting a visible 5 minute countdown, so
                // the Timers tab shows it running instead of a paused 00:00. (clock-ds)
                int ti = find_timer(id);
                if (ti >= 0) {
                    g_timers[ti].state = ClockApi::TIMER_RUNNING;
                    g_timers[ti].remaining_ms = 5 * 60 * 1000;
                    if (g_timers[ti].total_ms < g_timers[ti].remaining_ms)
                        g_timers[ti].total_ms = g_timers[ti].remaining_ms;
                }
                pop_ring_front();
                bump_locked();
                ok = true;
            } else if (g_snooze_n < kSnoozeMax) {
                int delay = 9 * 60;
                int ai = find_alarm(id);
                if (ai >= 0 && g_alarms[ai].snooze_min) delay = g_alarms[ai].snooze_min * 60;
                SnoozeItem& s = g_snooze[g_snooze_n++];
                kzero(&s, (uint32_t)sizeof(s));
                s.kind = kind;
                s.id = id;
                s.tone = tone;
                s.at = nowu + delay;
                kcopy(s.label, label, CLOCK_LABEL_CAP);
                pop_ring_front();
                bump_locked();
                ok = true;
            }
        }
    }
    if (ok) { save_store(); write_snapshot(); }
    return ok;
}

bool do_ring(ClockApi::RingState* out) {
    SpinLockGuard g(g_lock);
    if (out) {
        kzero(out, (uint32_t)sizeof(*out));
        if (g_ring_n > 0) {
            out->ringing = 1;
            out->kind = g_ringq[0].kind;
            out->id = g_ringq[0].id;
            out->since_utc = g_ringq[0].since;
            out->count = g_ring_n;
            kcopy(out->label, g_ringq[0].label, CLOCK_LABEL_CAP);
        }
    }
    return g_ring_n > 0;
}

// missed alarms between two utc instants (the machine was off). posts one
// notification per alarm with the latest missed occurrence.
void missed_scan(int32_t from, int32_t to) {
    for (int i = 0; i < g_alarm_n; i++) {
        ClockApi::Alarm& a = g_alarms[i];
        if (!a.enabled) continue;
        int32_t at = 0;
        if (a.mask == 0) {
            if (a.once_utc_s > from && a.once_utc_s <= to) at = a.once_utc_s;
        } else {
            bool d = false;
            int32_t off_f = offset_at(from, &d);
            int32_t off_t = offset_at(to, &d);
            int64_t lf = (int64_t)from + off_f;
            int64_t lt = (int64_t)to + off_t;
            int64_t d0 = lf / 86400;
            int64_t d1 = lt / 86400;
            if (d1 - d0 > 31) d0 = d1 - 31;   // a long power-off reports once
            for (int64_t day = d0; day <= d1; day++) {
                int wd = weekday_of_day(day);
                if (!(a.mask & (uint8_t)(1u << (wd - 1)))) continue;
                int64_t local_s = day * 86400 + (int64_t)a.h * 3600 + (int64_t)a.m * 60;
                int64_t utc = TimeManager::ToUTC(local_s);
                if (utc > from && utc <= to && (int32_t)utc > at) at = (int32_t)utc;
            }
        }
        if (at) {
            const char* body = a.label[0] ? a.label : "a scheduled alarm";
            NotificationManager::PostFrom("Clock", "Missed alarm", body,
                                          NotificationManager::ICON_WARNING, 12000);
            if (a.mask == 0) { a.enabled = 0; a.once_utc_s = 0; bump_locked(); }
        }
    }
}

// the self-test
int32_t days_from_civil(int y, int mo, int d) {
    y -= mo <= 2;
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (unsigned)((153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + d - 1);
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int)doe - 719468;
}
int32_t mkutc(int y, int mo, int d, int h, int mi, int s) {
    return days_from_civil(y, mo, d) * 86400 + h * 3600 + mi * 60 + s;
}

void test_reset() {
    SpinLockGuard g(g_lock);
    g_alarm_n = g_timer_n = g_city_n = 0;
    g_ring_n = g_snooze_n = 0;
    g_next_alarm_id = g_next_timer_id = 1;
    kzero(g_alarms, (uint32_t)sizeof(g_alarms));
    kzero(g_timers, (uint32_t)sizeof(g_timers));
    kzero(g_cities, (uint32_t)sizeof(g_cities));
    kzero(g_ringq, (uint32_t)sizeof(g_ringq));
    kzero(g_snooze, (uint32_t)sizeof(g_snooze));
    g_ring_since_ms = g_tone_next_ms = 0;
}

}  // namespace

// the weak panel stub: apps/clock_ring.cpp (the UI half) provides the strong
// definition once it is merged. (clock-ds)
namespace ClockRingPanel {
__attribute__((weak)) void Pump() {}
}

namespace AlarmService {

void Init() {
    if (g_inited) return;
    g_inited = true;
    KVFS::Mkdirs(kStoreDir);
    load_store();
    int32_t nowu = now_utc();
    if (g_last_seen > 0 && nowu > g_last_seen + 5) missed_scan(g_last_seen, nowu);
    {
        SpinLockGuard g(g_lock);
        for (int i = 0; i < g_alarm_n; i++)
            g_alarms[i].next_fire_utc = g_alarms[i].enabled ? next_fire_for(g_alarms[i], nowu) : 0;
        g_last_seen = nowu;
    }
    g_last_core_ms = now_ms();
    g_last_save_ms = g_last_core_ms;
    g_last_snap_ms = g_last_core_ms;
    save_store();
    write_snapshot();
    SerialLogger::Log("[clock] service up, ");
    SerialLogger::LogDec(g_alarm_n);
    SerialLogger::Log(" alarms, ");
    SerialLogger::LogDec(g_timer_n);
    SerialLogger::Log(" timers\r\n");
}

void Tick() {
    if (g_test) return;              // the self-test drives the service itself
    if (!g_inited) Init();
    uint32_t nowm = now_ms();
    if ((uint32_t)(nowm - g_last_core_ms) >= kCoreMs) tick_core();
    ClockRingPanel::Pump();
}

void ShutdownSave() {
    if (!g_inited || !store_changed()) return;
    save_store();
}

uint32_t NextIn() {
    const int32_t nowu = now_utc();
    int64_t best = 0;
    auto take = [&](int64_t in) { if (in < 1) in = 1; if (!best || in < best) best = in; };
    SpinLockGuard g(g_lock);
    for (int i = 0; i < g_timer_n; i++)
        if (g_timers[i].state == ClockApi::TIMER_RUNNING) take(g_timers[i].remaining_ms / 1000);
    for (int i = 0; i < g_snooze_n; i++) take((int64_t)g_snooze[i].at - nowu);
    for (int i = 0; i < g_alarm_n; i++)
        if (g_alarms[i].enabled && g_alarms[i].next_fire_utc > 0) take((int64_t)g_alarms[i].next_fire_utc - nowu);
    return (uint32_t)best;
}

void Slept(uint32_t seconds) {
    SpinLockGuard g(g_lock);
    for (int i = 0; i < g_timer_n; i++) {
        ClockApi::TimerInfo& t = g_timers[i];
        if (t.state != ClockApi::TIMER_RUNNING) continue;
        int64_t left = (int64_t)t.remaining_ms - (int64_t)seconds * 1000;
        t.remaining_ms = left < 0 ? 0 : (int32_t)left;
    }
    bump_locked();
}

bool Ringing() { return __atomic_load_n(&g_ring_n, __ATOMIC_RELAXED) > 0; }

bool HandleAction(const struct KssReq& r) {
    const char* a = r.action;
    if (keq(a, "clock.alarm.add")) {
        ClockApi::Alarm al;
        kzero(&al, (uint32_t)sizeof(al));
        al.enabled = r.b[0] ? 1 : 0;
        al.h = (uint8_t)r.a[0];
        al.m = (uint8_t)r.a[1];
        al.mask = (uint8_t)r.a[2];
        al.tone = (uint8_t)r.a[3];
        al.snooze_min = (uint8_t)(r.b[1] > 0 ? r.b[1] : 9);
        al.once_utc_s = r.b[2];
        kcopy(al.label, r.key, CLOCK_LABEL_CAP);
        return alarm_add(al) >= 0;
    }
    if (keq(a, "clock.alarm.update")) {
        ClockApi::Alarm al;
        kzero(&al, (uint32_t)sizeof(al));
        al.id = r.ival;
        al.enabled = r.b[0] ? 1 : 0;
        al.h = (uint8_t)r.a[0];
        al.m = (uint8_t)r.a[1];
        al.mask = (uint8_t)r.a[2];
        al.tone = (uint8_t)r.a[3];
        al.snooze_min = (uint8_t)(r.b[1] > 0 ? r.b[1] : 9);
        al.once_utc_s = r.b[2];
        kcopy(al.label, r.key, CLOCK_LABEL_CAP);
        return alarm_update(al);
    }
    if (keq(a, "clock.alarm.del")) return alarm_remove(r.ival);
    if (keq(a, "clock.alarm.enable")) return alarm_enable(r.ival, r.uval != 0);
    if (keq(a, "clock.timer.add")) return timer_add(r.key, r.ival, (int)r.uval) >= 0;
    if (keq(a, "clock.timer.pause")) return timer_pause(r.ival);
    if (keq(a, "clock.timer.resume")) return timer_resume(r.ival);
    if (keq(a, "clock.timer.del")) return timer_remove(r.ival);
    if (keq(a, "clock.world.add")) return world_add(r.key, r.ival, r.uval != 0) >= 0;
    if (keq(a, "clock.world.del")) return world_remove(r.ival);
    if (keq(a, "clock.world.dst")) return world_set_dst(r.ival, r.uval != 0);
    if (keq(a, "clock.ring.snooze")) return do_snooze();
    if (keq(a, "clock.ring.dismiss")) return do_dismiss();
    return false;
}

void BootTestEntry() {
    Scheduler::SleepMs(15000);
    int pass = 0, fail = 0;
    // the test writes its own data to the real store; keep the user's file so a
    // kurono.clocktest=1 boot never loses real alarms. (clock-ds)
    uint8_t store_backup[sizeof(ClockStore)];
    int backup_n = KVFS::ReadFile(kStorePath, store_backup, (uint32_t)sizeof(store_backup));
    if (backup_n != (int)sizeof(ClockStore)) backup_n = -1;
    auto ok = [&](bool cond, const char* what) {
        if (cond) { pass++; }
        else {
            fail++;
            SerialLogger::Log("[clocktest] FAIL ");
            SerialLogger::Log(what);
            SerialLogger::Log("\r\n");
        }
    };

    // save the clock state we borrow, restore it at the end.
    char orig_zone[40];
    kcopy(orig_zone, TimeManager::Zone(), (int)sizeof(orig_zone));
    int32_t orig_off = UIConfig::Int("clock.tz_minutes", 0);
    bool orig_dst = UIConfig::Bool("clock.dst", false);

    g_test = true;
    g_test_ms = 0;
    TimeManager::SetZone("");
    TimeManager::SetTimezoneMinutes(0);
    TimeManager::EnableDST(false);

    // 1: once alarm next-fire (Mon 07:30 from Mon 06:00, utc == local)
    {
        test_reset();
        g_test_utc = mkutc(2026, 1, 5, 6, 0, 0);
        ClockApi::Alarm a; kzero(&a, sizeof(a));
        a.enabled = 1; a.h = 7; a.m = 30; a.mask = 0; a.snooze_min = 9;
        int id = alarm_add(a);
        int32_t nf = id >= 0 ? g_alarms[0].next_fire_utc : 0;
        ok(nf == mkutc(2026, 1, 5, 7, 30, 0), "once alarm next fire");
    }
    // 1b: editing a once alarm (mask 0, once 0) recomputes its once time
    {
        test_reset();
        g_test_utc = mkutc(2026, 1, 5, 6, 0, 0);
        ClockApi::Alarm a; kzero(&a, sizeof(a));
        a.enabled = 1; a.h = 7; a.m = 30; a.mask = 0; a.snooze_min = 9;
        alarm_add(a);
        ClockApi::Alarm b = g_alarms[0];
        b.h = 8; b.m = 0; b.once_utc_s = 0;
        bool up = alarm_update(b);
        ok(up && g_alarms[0].once_utc_s == mkutc(2026, 1, 5, 8, 0, 0),
           "once alarm update recomputes the once time");
    }
    // 2: weekday alarm (Monday 07:00 from Sunday noon -> +19 h)
    {
        test_reset();
        g_test_utc = mkutc(2026, 1, 4, 12, 0, 0);
        ClockApi::Alarm a; kzero(&a, sizeof(a));
        a.enabled = 1; a.h = 7; a.m = 0; a.mask = 0x01; a.snooze_min = 9;
        alarm_add(a);
        int32_t nf = g_alarms[0].next_fire_utc;
        ok(nf - g_test_utc == 19 * 3600, "weekday alarm next fire");
    }
    // 3: midnight crossing (00:05 from 23:50 -> +15 min)
    {
        test_reset();
        g_test_utc = mkutc(2026, 1, 5, 23, 50, 0);
        ClockApi::Alarm a; kzero(&a, sizeof(a));
        a.enabled = 1; a.h = 0; a.m = 5; a.mask = 0x7F; a.snooze_min = 9;
        alarm_add(a);
        int32_t nf = g_alarms[0].next_fire_utc;
        ok(nf - g_test_utc == 15 * 60, "midnight crossing next fire");
    }
    // 4: a time change: the same local 07:00 alarm moves with the offset
    {
        test_reset();
        g_test_utc = mkutc(2026, 1, 5, 0, 0, 0);
        ClockApi::Alarm a; kzero(&a, sizeof(a));
        a.enabled = 1; a.h = 7; a.m = 0; a.mask = 0x7F; a.snooze_min = 9;
        alarm_add(a);
        int32_t nf0 = g_alarms[0].next_fire_utc;
        TimeManager::SetTimezoneMinutes(60);
        int32_t nf1 = next_fire_for(g_alarms[0], g_test_utc);
        TimeManager::SetTimezoneMinutes(0);
        ok(nf0 - g_test_utc == 7 * 3600, "time change before");
        ok(nf1 - g_test_utc == 6 * 3600, "time change after");
    }
    // 5: fire with a simulated clock, then snooze and fire again
    {
        test_reset();
        g_test_utc = mkutc(2026, 1, 5, 23, 0, 0);
        g_test_ms = 1000;
        g_last_core_ms = 1000;
        ClockApi::Alarm a; kzero(&a, sizeof(a));
        a.enabled = 1; a.h = 23; a.m = 1; a.mask = 0x7F; a.snooze_min = 1;
        alarm_add(a);
        g_test_utc = mkutc(2026, 1, 5, 23, 1, 0);
        g_test_ms += 60000;
        tick_core();
        ClockApi::RingState rs;
        bool ringing = do_ring(&rs);
        ok(ringing && rs.kind == ClockApi::RING_ALARM, "alarm fires on the simulated clock");
        bool snoozed = do_snooze();
        ok(snoozed && !do_ring(&rs), "snooze stops the ring");
        g_test_utc += 60;
        g_test_ms += 60000;
        tick_core();
        ok(do_ring(&rs) && rs.kind == ClockApi::RING_ALARM, "snooze rings again");
        do_dismiss();
    }
    // 5b: a snoozed alarm that is then deleted must not ring
    {
        test_reset();
        g_test_utc = mkutc(2026, 1, 5, 23, 0, 0);
        g_test_ms = 4000;
        g_last_core_ms = 4000;
        ClockApi::Alarm a; kzero(&a, sizeof(a));
        a.enabled = 1; a.h = 23; a.m = 1; a.mask = 0x7F; a.snooze_min = 1;
        int id = alarm_add(a);
        g_test_utc = mkutc(2026, 1, 5, 23, 1, 0);
        g_test_ms += 60000;
        tick_core();
        do_snooze();
        alarm_remove(id);
        g_test_utc += 120;
        g_test_ms += 120000;
        tick_core();
        ClockApi::RingState rs;
        ok(!do_ring(&rs), "deleted alarm does not ring from a parked snooze");
    }
    // 6: timer accuracy (fires only after the full interval)
    {
        test_reset();
        g_test_ms = 2000;
        g_last_core_ms = 2000;
        int32_t id = timer_add("tea", 5000, 0);
        ok(id >= 0, "timer add");
        g_test_ms += 4999;
        tick_core();
        ClockApi::RingState rs;
        ok(!do_ring(&rs), "timer holds before its deadline");
        g_test_ms += 2;
        tick_core();
        ok(do_ring(&rs) && rs.kind == ClockApi::RING_TIMER, "timer fires at its deadline");
        do_dismiss();
    }
    // 7: persistence round trip
    {
        test_reset();
        g_test_utc = mkutc(2026, 1, 5, 6, 0, 0);
        ClockApi::Alarm a; kzero(&a, sizeof(a));
        a.enabled = 1; a.h = 8; a.m = 15; a.mask = 0x3E; a.tone = 2; a.snooze_min = 5;
        kcopy(a.label, "roundtrip", CLOCK_LABEL_CAP);
        alarm_add(a);
        timer_add("t", 60000, 1);
        save_store();
        int want_alarms = g_alarm_n, want_timers = g_timer_n;
        test_reset();
        load_store();
        bool good = g_alarm_n == want_alarms && g_timer_n == want_timers &&
                    g_alarm_n == 1 && g_alarms[0].h == 8 && g_alarms[0].m == 15 &&
                    g_alarms[0].mask == 0x3E && g_alarms[0].tone == 2 &&
                    keq(g_alarms[0].label, "roundtrip");
        ok(good, "persistence round trip");
    }

    // 8: a missed alarm from the powered-off window is reported (once consumed)
    {
        test_reset();
        g_test_utc = mkutc(2026, 1, 5, 6, 0, 0);
        ClockApi::Alarm a; kzero(&a, sizeof(a));
        a.enabled = 1; a.h = 7; a.m = 30; a.mask = 0; a.snooze_min = 9;
        int id = alarm_add(a);
        NotificationManager::HistoryClear();
        NotificationManager::Clear();
        missed_scan(mkutc(2026, 1, 5, 6, 0, 0), mkutc(2026, 1, 5, 9, 0, 0));
        bool found = false;
        for (int i = 0; i < NotificationManager::HistoryCount(); i++) {
            NotificationManager::Record r;
            if (NotificationManager::HistoryGet(i, &r) &&
                keq(r.app, "Clock") && keq(r.title, "Missed alarm")) { found = true; break; }
        }
        ok(found, "missed alarm is reported");
        int ai = find_alarm(id);
        ok(ai < 0 || g_alarms[ai].enabled == 0, "missed once alarm is consumed");
    }

    // restore the borrowed clock state and the user's store, then resume the
    // normal service with the real data. (clock-ds)
    test_reset();
    TimeManager::SetTimezoneMinutes(orig_off);
    TimeManager::EnableDST(orig_dst);
    TimeManager::SetZone(orig_zone);
    if (backup_n == (int)sizeof(ClockStore))
        KVFS::WriteFile(kStorePath, store_backup, (uint32_t)backup_n);
    else
        KVFS::Unlink(kStorePath);
    load_store();   // back to the user's real data in memory too
    g_test = false;
    {
        SpinLockGuard g(g_lock);
        int32_t nowu = now_utc();
        for (int i = 0; i < g_alarm_n; i++)
            g_alarms[i].next_fire_utc = g_alarms[i].enabled ? next_fire_for(g_alarms[i], nowu) : 0;
        g_last_seen = nowu;
        g_last_core_ms = now_ms();
        g_last_save_ms = g_last_core_ms;
        g_last_snap_ms = g_last_core_ms;
        bump_locked();
    }

    SerialLogger::Log("[clocktest] ");
    if (fail == 0) {
        SerialLogger::Log("PASS ");
        SerialLogger::LogDec(pass);
        SerialLogger::Log("/");
        SerialLogger::LogDec(pass + fail);
    } else {
        SerialLogger::Log("FAIL ");
        SerialLogger::LogDec(pass);
        SerialLogger::Log("/");
        SerialLogger::LogDec(pass + fail);
    }
    SerialLogger::Log("\r\n");
    for (;;) Scheduler::SleepMs(600000);
}

void BootSeedEntry() {
    Scheduler::SleepMs(15000);
    test_reset();
    int32_t nowu = now_utc();
    {
        SpinLockGuard g(g_lock);
        g_test = false;
    }
    ClockApi::Alarm a; kzero(&a, sizeof(a));
    a.enabled = 1; a.h = 7; a.m = 30; a.mask = 0x1F; a.tone = 0; a.snooze_min = 9;
    kcopy(a.label, "Wake up", CLOCK_LABEL_CAP);
    alarm_add(a);
    kzero(&a, sizeof(a));
    a.enabled = 1; a.h = 9; a.m = 0; a.mask = 0; a.tone = 1; a.snooze_min = 9;
    kcopy(a.label, "Standup", CLOCK_LABEL_CAP);
    alarm_add(a);
    timer_add("Tea", 5 * 60 * 1000, 0);
    timer_add("Focus", 25 * 60 * 1000, 1);
    world_add("Tokyo", 540, false);
    world_add("New York", -300, false);
    save_store();
    (void)nowu;

    Scheduler::SleepMs(5000);   // ring about 20 s after boot
    int32_t rid = 0;
    char label[CLOCK_LABEL_CAP];
    kcopy(label, "Wake up", CLOCK_LABEL_CAP);
    {
        SpinLockGuard g(g_lock);
        if (g_alarm_n > 0) rid = g_alarms[0].id;
        push_ring(ClockApi::RING_ALARM, rid, label, 0, now_utc());
        bump_locked();
    }
    NotificationManager::PostFrom("Clock", "Alarm", label,
                                  NotificationManager::ICON_WARNING, 8000);
    write_snapshot();
    for (;;) Scheduler::SleepMs(600000);
}

}  // namespace AlarmService

// the kernel backend of the shared app API
namespace ClockApi {

bool Now(NowInfo* out) {
    if (!out) return false;
    SysTime u = TimeManager::NowUTC();
    int64_t utc = (int64_t)(u.us / 1000000ull);
    int32_t off = 0;
    bool dst = false;
    const char* abbr = "";
    TimeManager::LocalAtUTC(u, &off, &dst, &abbr);
    DateTime lt = TimeManager::NowLocalDateTime();
    out->utc_s = (int32_t)utc;
    out->local_s = (int32_t)TimeManager::ToLocal(utc);
    out->offset_s = off;
    out->dst = dst ? 1 : 0;
    out->h24 = UIConfig::Bool("clock.24h", true) ? 1 : 0;
    out->wday = lt.dow;
    out->h = lt.h;
    out->m = lt.m;
    out->s = lt.s;
    return true;
}

int AlarmList(Alarm* out, int max) {
    if (!out || max <= 0) return 0;
    SpinLockGuard g(g_lock);
    int n = g_alarm_n < max ? g_alarm_n : max;
    for (int i = 0; i < n; i++) out[i] = g_alarms[i];
    return n;
}

int AlarmAdd(const Alarm* a) { return a ? alarm_add(*a) : -1; }
bool AlarmUpdate(const Alarm* a) { return a ? alarm_update(*a) : false; }
bool AlarmRemove(int id) { return alarm_remove(id); }
bool AlarmEnable(int id, bool on) { return alarm_enable(id, on); }

int TimerList(TimerInfo* out, int max) {
    if (!out || max <= 0) return 0;
    SpinLockGuard g(g_lock);
    int n = g_timer_n < max ? g_timer_n : max;
    for (int i = 0; i < n; i++) out[i] = g_timers[i];
    return n;
}
int TimerAdd(const char* label, int32_t total_ms, int tone) { return timer_add(label, total_ms, tone); }
bool TimerPause(int id) { return timer_pause(id); }
bool TimerResume(int id) { return timer_resume(id); }
bool TimerRemove(int id) { return timer_remove(id); }

int WorldList(WorldCity* out, int max) {
    if (!out || max <= 0) return 0;
    SpinLockGuard g(g_lock);
    int n = g_city_n < max ? g_city_n : max;
    for (int i = 0; i < n; i++) out[i] = g_cities[i];
    return n;
}
int WorldAdd(const char* name, int32_t offset_min, bool dst) { return world_add(name, offset_min, dst); }
bool WorldRemove(int index) { return world_remove(index); }
bool WorldSetDst(int index, bool dst) { return world_set_dst(index, dst); }

bool Ring(RingState* out) { return do_ring(out); }
bool Snooze() { return do_snooze(); }
bool Dismiss() { return do_dismiss(); }
int ToneCount() { return 3; }

}  // namespace ClockApi

