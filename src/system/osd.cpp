// osd: see osd.h. the event side of the on-screen indicators. one latest indicator lives in static
// storage. Show() records it under a short irq-safe spinlock and asks the compositor for a frame.
// Peek() is the lock-free read the UI does in the overlay pass. nothing here draws, allocates or waits
// on anything but that spinlock.
#include "osd.h"
#include "ui_config.h"
#include "kos.h"                  // Kos::Cmdline() for the show/demo boot flags
#include "../drivers/audio_mixer.h"   // volume on = not muted
#include "../drivers/graphics.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../proc/smp.h"
#include "../proc/spinlock.h"
#include "../proc/scheduler.h"
#include "../ui/style.h"           // osdtest.style
#include "../ui/desktop.h"         // taskbar geometry after a style switch

namespace {

const uint32_t OSD_MS       = 1500;   // the brief's ~1.5 s
const uint32_t FRAME_TAIL_MS = 400;   // one more frame after the fade-out
const int      LABEL_CAP    = (int)sizeof(((Osd::State*)0)->label);

Spinlock g_lock;
volatile bool     g_ready = false;
bool     g_have   = false;
int      g_kind   = (int)Osd::KIND_NONE;
int      g_value  = -1;
bool     g_on     = false;
char     g_label[LABEL_CAP];
uint32_t g_born = 0, g_update = 0, g_duration = 0;
volatile uint32_t g_seq = 0;

void copy_label(char* d, const char* s) {
    int i = 0;
    if (s) while (s[i] && i < LABEL_CAP - 1) { d[i] = s[i]; i++; }
    d[i] = 0;
}

bool same(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

// the one real show, with an explicit visible time (demo/show flags use it).
void show_dur(Osd::Kind kind, int value, bool on, const char* label, uint32_t duration_ms) {
    if (kind <= Osd::KIND_NONE || kind >= Osd::KIND_COUNT) return;
    if (!Osd::Enabled()) return;
    if (value < 0) value = -1;
    else if (value > 100) value = 100;
    uint32_t now = Timer::GetRealMs();
    uint64_t flags;
    g_lock.LockIrqSave(&flags);
    // same kind while still live: update in place, keep born_ms, extend the
    // deadline. once the episode has expired it is a new one.
    bool live = g_have && g_duration > 0 && (uint32_t)(now - g_update) < g_duration;
    if (!live || g_kind != (int)kind) g_born = now;
    g_have = true;
    g_kind = (int)kind;
    g_value = value;
    g_on = on;
    copy_label(g_label, label);
    g_update = now;
    g_duration = duration_ms;
    __atomic_add_fetch(&g_seq, 1u, __ATOMIC_RELAXED);
    g_lock.UnlockIrqRestore(flags);
    Graphics::MarkUIDirty();
    Graphics::RequestFrameAt(now + duration_ms + FRAME_TAIL_MS);
}

Osd::Kind kind_from_name(const char* n) {
    if (same(n, "volume"))       return Osd::KIND_VOLUME;
    if (same(n, "mute"))         return Osd::KIND_MUTE;
    if (same(n, "mic"))          return Osd::KIND_MIC;
    if (same(n, "brightness"))   return Osd::KIND_BRIGHTNESS;
    if (same(n, "kbdbacklight")) return Osd::KIND_KBD_BACKLIGHT;
    if (same(n, "caps"))         return Osd::KIND_CAPS;
    if (same(n, "num"))          return Osd::KIND_NUM;
    if (same(n, "scroll"))       return Osd::KIND_SCROLL;
    if (same(n, "layout"))       return Osd::KIND_LAYOUT;
    if (same(n, "wifi"))         return Osd::KIND_WIFI;
    if (same(n, "airplane"))     return Osd::KIND_AIRPLANE;
    return Osd::KIND_NONE;
}

// value of a boot token that starts at a word boundary, or nullptr.
const char* cmd_value(const char* key) {
    const char* c = Kos::Cmdline();
    int kl = 0;
    while (key[kl]) kl++;
    for (const char* p = c; p && *p; p++) {
        if (p != c && p[-1] != ' ') continue;
        bool hit = true;
        for (int i = 0; i < kl; i++) if (!p[i] || p[i] != key[i]) { hit = false; break; }
        if (hit) return p + kl;
    }
    return nullptr;
}

// test-boot overrides the screenshot helpers share: style, appearance and the
// pill position, all non-persistent.
void apply_test_overrides() {
    const char* v;
    if ((v = cmd_value("kurono.osdtest.style="))) {
        if (v[0] == 'c' || v[0] == 'm') {
            bool modern = v[0] == 'm';
            UIConfig::Set("ui.style", modern ? "modern" : "classic", false);
            UIStyle::Apply();
            // the dock/taskbar y and the free desktop area depend on the style;
            // these read ui.conf but do not reload it.
            Taskbar::ReloadFromConfig();
            Taskbar::ApplyDesktopArea();
            Graphics::MarkUIDirty();
        }
    }
    if ((v = cmd_value("kurono.osdtest.appearance="))) {
        // MDraw::Pal() reads ui.appearance live, so no config reload here:
        // DesktopEnvironment::ReloadFromConfig() would re-read ui.conf and wipe
        // this non-persistent value (and the style override above).
        UIConfig::Set("ui.appearance", v[0] == 'l' ? "light" : "dark", false);
        Graphics::MarkUIDirty();
    }
    if ((v = cmd_value("kurono.osdtest.position=")))
        UIConfig::Set("osd.position", v[0] == 't' ? "top" : "bottom", false);
}

}  // namespace

namespace Osd {

void Show(Kind kind, int value, bool on, const char* label) {
    show_dur(kind, value, on, label, OSD_MS);
}

// volume carries "not muted" so the UI can pick the muted speaker without a
// second read; a muted mixer still opens the volume pill with on = false.
void ShowVolume(int pct) {
    Show(KIND_VOLUME, pct, !AudioMixer::GetMasterMute(), nullptr);
}
void ShowMute(bool muted) { Show(KIND_MUTE, -1, muted, nullptr); }
void ShowMic(bool muted)  { Show(KIND_MIC, -1, muted, nullptr); }
void ShowBrightness(int pct) { Show(KIND_BRIGHTNESS, pct, pct > 0, nullptr); }
void ShowKbdBacklight(int pct) { Show(KIND_KBD_BACKLIGHT, pct, pct > 0, nullptr); }
void ShowLock(Kind lock, bool on) {
    if (lock != KIND_CAPS && lock != KIND_NUM && lock != KIND_SCROLL) return;
    Show(lock, -1, on, nullptr);
}
void ShowLayout(const char* name) { Show(KIND_LAYOUT, -1, true, name); }
void ShowWifi(bool on) { Show(KIND_WIFI, -1, on, nullptr); }
void ShowAirplane(bool on) { Show(KIND_AIRPLANE, -1, on, nullptr); }

void Hide() {
    uint32_t now = Timer::GetRealMs();
    uint64_t flags;
    g_lock.LockIrqSave(&flags);
    if (g_have) {
        g_update = now;
        g_duration = 0;
        __atomic_add_fetch(&g_seq, 1u, __ATOMIC_RELAXED);
    }
    g_lock.UnlockIrqRestore(flags);
    Graphics::MarkUIDirty();
}

bool Peek(State* out) {
    if (!out) return false;
    uint32_t now = Timer::GetRealMs();
    uint64_t flags;
    g_lock.LockIrqSave(&flags);
    out->have = g_have;
    out->kind = g_kind;
    out->value = g_value;
    out->on = g_on;
    for (int i = 0; i < LABEL_CAP; i++) out->label[i] = g_label[i];
    out->born_ms = g_born;
    out->update_ms = g_update;
    out->duration_ms = g_duration;
    out->seq = g_seq;
    out->age_ms = g_have ? (uint32_t)(now - g_update) : 0;
    out->active = g_have && g_duration > 0 && (uint32_t)(now - g_update) < g_duration;
    g_lock.UnlockIrqRestore(flags);
    return out->have;
}

bool Enabled() {
    if (!__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE)) return false;
    return UIConfig::Bool("osd.enabled", true);
}

int Position() {
    return same(UIConfig::Str("osd.position", "bottom"), "top") ? 1 : 0;
}

uint32_t Serial() { return __atomic_load_n(&g_seq, __ATOMIC_ACQUIRE); }

void LoadSettings() {
    // Enabled()/Position() read ui.conf live; this only unlocks Show().
    __atomic_store_n(&g_ready, (bool)true, __ATOMIC_RELEASE);
    SerialLogger::Log("[osd] indicators ");
    SerialLogger::Log(UIConfig::Bool("osd.enabled", true) ? "on" : "off");
    SerialLogger::Log(", ");
    SerialLogger::Log(Position() ? "top" : "bottom");
    SerialLogger::Log(" centre\r\n");
}

// boot self-test: kurono.osdtest=1
namespace {

volatile int      g_ready_w = 0;
volatile int      g_go = 0;
volatile int      g_done = 0;
volatile uint32_t g_cpu_mask = 0;
const int OSD_WORKERS = 3;
const int OSD_CALLS_PER = 5;

template <int IDX>
void worker_entry() {
    __atomic_add_fetch(&g_ready_w, 1, __ATOMIC_ACQ_REL);
    while (!__atomic_load_n(&g_go, __ATOMIC_ACQUIRE)) Scheduler::SleepMs(1);
    for (int i = 0; i < OSD_CALLS_PER; i++) {
        uint32_t c = SMP::CpuIndex() & 31;
        __atomic_or_fetch(&g_cpu_mask, 1u << c, __ATOMIC_RELAXED);
        Osd::Show(Osd::KIND_VOLUME, 10 + IDX * 10 + i, true, nullptr);
    }
    __atomic_add_fetch(&g_done, 1, __ATOMIC_ACQ_REL);
    for (;;) Scheduler::SleepMs(600000);
}

}  // namespace

void BootTestEntry() {
    Scheduler::SleepMs(15000);   // after the desktop and audio are up
    int fails = 0;
    auto fail = [&](const char* why) {
        fails++;
        SerialLogger::Log("[osdtest] FAIL "); SerialLogger::Log(why); SerialLogger::Log("\r\n");
    };
    State s;
    bool orig_enabled = UIConfig::Bool("osd.enabled", true);
    UIConfig::SetInt("osd.enabled", 1, false);

    // 1: basic show, then coalescing keeps born_ms and advances seq.
    Hide();
    ShowVolume(30);
    Peek(&s);
    if (!s.active || s.kind != KIND_VOLUME || s.value != 30) fail("volume show");
    if (s.label[LABEL_CAP - 1] != 0) fail("label not terminated");
    uint32_t born = s.born_ms, seq = s.seq;
    Scheduler::SleepMs(200);
    ShowVolume(60);
    Peek(&s);
    if (s.value != 60) fail("coalesce did not update value");
    if (s.born_ms != born) fail("coalesce moved born_ms");
    if (s.seq <= seq) fail("coalesce did not advance seq");
    if (!s.active) fail("coalescing ended the episode");

    // 2: a different kind starts a new episode.
    uint32_t born2 = s.born_ms;
    Scheduler::SleepMs(50);
    ShowBrightness(40);
    Peek(&s);
    if (s.kind != KIND_BRIGHTNESS || s.value != 40) fail("brightness show");
    if (s.born_ms == born2) fail("new kind did not start a new episode");

    // 3: timeout.
    Scheduler::SleepMs(OSD_MS + 150);
    Peek(&s);
    if (s.active) fail("indicator did not time out");

    // 4: a second press extends the deadline.
    ShowVolume(20);
    Scheduler::SleepMs(900);
    ShowVolume(30);
    Scheduler::SleepMs(900);
    Peek(&s);
    if (!s.active) fail("coalescing did not extend the deadline");
    Scheduler::SleepMs(700);
    Peek(&s);
    if (s.active) fail("extended indicator did not time out");

    // 5: Hide() ends it now but keeps the last kind/value for the exit animation.
    ShowVolume(55);
    Peek(&s);
    uint32_t seq_hide = s.seq;
    Hide();
    Peek(&s);
    if (s.active) fail("Hide left the indicator active");
    if (!s.have || s.kind != KIND_VOLUME || s.value != 55) fail("Hide lost the last state");
    if (s.seq <= seq_hide) fail("Hide did not advance seq");

    // 6: osd.enabled = 0 suppresses new events.
    UIConfig::SetInt("osd.enabled", 0, false);
    Hide();
    ShowVolume(99);
    Peek(&s);
    if (s.active) fail("disabled setting still showed an indicator");
    UIConfig::SetInt("osd.enabled", 1, false);

    // 7: the same API from several cpus; every call must be accepted.
    Hide();
    __atomic_store_n(&g_ready_w, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_done, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_cpu_mask, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_go, 0, __ATOMIC_RELEASE);
    const uint32_t seq0 = Serial();
    int want = (int)SMP::OnlineCount();
    if (want > OSD_WORKERS) want = OSD_WORKERS;
    if (want < 1) want = 1;
    static const char* names[OSD_WORKERS] = { "osdcpu0", "timekeeper", "audio" };
    KernelProcessEntry entries[OSD_WORKERS] = {
        worker_entry<0>, worker_entry<1>, worker_entry<2> };
    int spawned = 0;
    for (int i = 0; i < want; i++)
        if (Scheduler::SpawnKernelProcess(names[i], entries[i], PRIO_NORMAL, 16, 64)) spawned++;
    if (spawned != want) fail("could not spawn the show workers");
    uint64_t t0 = Timer::GetRealMs64();
    while (__atomic_load_n(&g_ready_w, __ATOMIC_ACQUIRE) < spawned) {
        if (Timer::GetRealMs64() - t0 > 5000) { fail("workers did not start"); break; }
        Scheduler::SleepMs(1);
    }
    __atomic_store_n(&g_go, 1, __ATOMIC_RELEASE);
    t0 = Timer::GetRealMs64();
    while (__atomic_load_n(&g_done, __ATOMIC_ACQUIRE) < spawned) {
        if (Timer::GetRealMs64() - t0 > 5000) { fail("workers did not finish"); break; }
        Scheduler::SleepMs(1);
    }
    uint32_t delta = Serial() - seq0;
    if (delta != (uint32_t)(spawned * OSD_CALLS_PER)) fail("concurrent shows lost");
    uint32_t mask = __atomic_load_n(&g_cpu_mask, __ATOMIC_ACQUIRE);
    int ncpu = 0;
    for (int b = 0; b < 32; b++) if (mask & (1u << b)) ncpu++;
    SerialLogger::Log("[osdtest] shows from ");
    SerialLogger::LogDec(ncpu); SerialLogger::Log(" cpu(s), ");
    SerialLogger::LogDec((int)delta); SerialLogger::Log(" events\r\n");
    if (SMP::OnlineCount() >= 2 && ncpu < 2) fail("shows never ran on a second cpu");

    UIConfig::SetInt("osd.enabled", orig_enabled ? 1 : 0, false);
    Hide();
    if (fails) {
        SerialLogger::Log("[osdtest] FAIL ");
        SerialLogger::LogDec(fails); SerialLogger::Log(" check(s)\r\n");
    } else {
        SerialLogger::Log("[osdtest] PASS\r\n");
    }
    for (;;) Scheduler::SleepMs(600000);
}

// kurono.osdtest=show:<kind>[:<value>]: one kind for 120 s, deterministic.
void BootShowEntry() {
    Scheduler::SleepMs(6000);
    apply_test_overrides();
    const char* p = cmd_value("kurono.osdtest=show:");
    if (!p) { for (;;) Scheduler::SleepMs(600000); }
    char name[16]; int n = 0;
    while (p[n] && p[n] != ':' && p[n] != ' ' && n < (int)sizeof(name) - 1) { name[n] = p[n]; n++; }
    name[n] = 0;
    int value = -1;
    if (p[n] == ':') {
        const char* v = p + n + 1;
        value = 0;
        while (*v >= '0' && *v <= '9') { value = value * 10 + (*v - '0'); v++; }
    }
    Kind k = kind_from_name(name);
    if (k == KIND_NONE) {
        SerialLogger::Log("[osdtest] show: unknown kind "); SerialLogger::Log(name); SerialLogger::Log("\r\n");
        for (;;) Scheduler::SleepMs(600000);
    }
    const char* label = (k == KIND_LAYOUT) ? "German" : nullptr;
    show_dur(k, value, true, label, 120000);
    SerialLogger::Log("[osdtest] showing "); SerialLogger::Log(name); SerialLogger::Log("\r\n");
    for (;;) Scheduler::SleepMs(600000);
}

// kurono.osdtest=demo: cycle every kind every 3 s.
void BootDemoEntry() {
    Scheduler::SleepMs(6000);
    apply_test_overrides();
    struct Demo { Kind k; int v; bool on; const char* label; };
    static const Demo demo[] = {
        { KIND_VOLUME,        65, true,  nullptr },
        { KIND_MUTE,          -1, true,  nullptr },
        { KIND_MIC,           -1, true,  nullptr },
        { KIND_BRIGHTNESS,    80, true,  nullptr },
        { KIND_KBD_BACKLIGHT, 60, true,  nullptr },
        { KIND_CAPS,          -1, true,  nullptr },
        { KIND_NUM,           -1, true,  nullptr },
        { KIND_SCROLL,        -1, false, nullptr },
        { KIND_LAYOUT,        -1, true,  "German" },
        { KIND_WIFI,          -1, true,  nullptr },
        { KIND_AIRPLANE,      -1, true,  nullptr },
    };
    const int n = (int)(sizeof(demo) / sizeof(demo[0]));
    int i = 0;
    for (;;) {
        show_dur(demo[i].k, demo[i].v, demo[i].on, demo[i].label, 3000);
        i = (i + 1) % n;
        Scheduler::SleepMs(3000);
    }
}

}  // namespace Osd

// end
