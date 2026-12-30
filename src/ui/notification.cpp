#include "notification.h"
// boxes the last Render put up, for Overlaps: only trusted while the set of
// cards is the same and none of them is moving.
static int g_tbox[8][4];
static bool g_tbox_on[8];
static int g_tbox_n = 0, g_tbox_live = -1;
static bool g_tbox_valid = false;
#include "theme.h"
#include "window_manager.h"
#include "frame_cost.h"
#include "theme_shell.h"
#include "ui_elements.h"          // animation easing helpers
#include "../drivers/graphics.h"
#include "../drivers/outputs.h"   // toasts stay on the primary output
#include "../drivers/timer.h"
#include "../drivers/serial.h"    // boot self-test lines
#include "../kernel/time.h"       // local time for the quiet hours + history stamps
#include "../proc/spinlock.h"     // one irq-safe lock for toasts/held/history
#include "../proc/smp.h"          // SMP::OnlineCount/CpuIndex for the boot test
#include "../proc/scheduler.h"    // kurono.dndtest kernel processes
#include "../system/ui_config.h"  // ui.dnd* persistence
#include "style.h"                 // modern vs classic toasts
#include "modern_draw.h"          // shared shell surfaces
#include "desktop.h"              // Taskbar::TopInset: toasts sit under the menu bar

// fixed storage - no heap, lives in bss.
NotificationManager::Toast NotificationManager::toasts[NotificationManager::MAX_TOASTS];
bool NotificationManager::initialized = false;

namespace {

// do not disturb + history state. Post/PostFrom run on many cpus,
// some of them with interrupts off; Render/Tick run on the gui thread. One short
// irq-safe spinlock covers the toast array, the held ring and the history.
// Nothing that can block (UIConfig writes, the window manager, graphics) ever
// runs while it is held: the ui.conf reads/writes happen outside, and Render
// copies the toasts out and draws them unlocked.
Spinlock g_nt_lock;
bool     g_manual = false;
NotificationManager::Schedule g_sched = { false, 22 * 60, 7 * 60, true };

// defined with the drawing helpers below (same unnamed namespace).
void copy_str(char* dst, const char* src, int cap);

// posts held while do not disturb is on: the newest HELD_RING of them plus the
// total count (HeldCount reports all, even past the ring).
struct HeldPost {
    char     app[24];
    char     title[48];
    char     body[96];
    int      icon;
    uint32_t duration_ms;
};
const int HELD_RING = 16;
const int REPLAY_MAX = 3;   // turning dnd off shows at most this many again
HeldPost g_held[HELD_RING];
int      g_held_total = 0;

// the last HISTORY_MAX posts, index 0 = newest.
NotificationManager::Record g_hist[NotificationManager::HISTORY_MAX];
int g_hist_count = 0;

// unix seconds, utc: the same formula the fs/linux layers use.
uint32_t wall_seconds() {
    return (uint32_t)(TimeManager::RealtimeBaseSeconds() + Timer::GetRealMs64() / 1000ull);
}

// minutes after local midnight; from > to spans midnight.
bool schedule_matches(const NotificationManager::Schedule& s, int now_min) {
    if (!s.enabled) return false;
    int from = s.from_min, to = s.to_min;
    if (from < 0) from = 0;
    if (from > 1439) from = 1439;
    if (to < 0) to = 0;
    if (to > 1439) to = 1439;
    if (from == to) return false;
    if (from < to) return now_min >= from && now_min < to;
    return now_min >= from || now_min < to;   // spans midnight
}

// asks the clock (the one the lock screen and the taskbar use) outside the lock.
bool quiet_now(const NotificationManager::Schedule& s) {
    if (!s.enabled) return false;
    DateTime dt = TimeManager::NowLocalDateTime();
    return schedule_matches(s, (int)dt.h * 60 + (int)dt.m);
}

void history_push_locked(const char* app, const char* title, const char* body,
                         int icon, bool held, uint32_t time) {
    if (g_hist_count < NotificationManager::HISTORY_MAX) g_hist_count++;
    for (int i = g_hist_count - 1; i > 0; i--) g_hist[i] = g_hist[i - 1];
    NotificationManager::Record& r = g_hist[0];
    copy_str(r.app,   app,   (int)sizeof(r.app));
    copy_str(r.title, title, (int)sizeof(r.title));
    copy_str(r.body,  body,  (int)sizeof(r.body));
    r.icon = icon;
    r.time = time;
    r.seen = false;
    r.held = held;
}

} // namespace

namespace {

// freestanding string copy with hard cap; always nul-terminates.
void copy_str(char* dst, const char* src, int cap) {
    if (cap <= 0) return;
    int i = 0;
    if (src) {
        for (; src[i] && i < cap - 1; i++) dst[i] = src[i];
    }
    dst[i] = 0;
}

// card geometry / animation tuning
constexpr int      CARD_W      = 320;
constexpr int      CARD_H      = 72;
constexpr int      MARGIN_X    = 16;   // gap from right edge
constexpr int      MARGIN_TOP  = 16;   // gap from top edge
constexpr int      GAP_Y       = 12;   // vertical gap between cards
constexpr int      CORNER      = 12;
constexpr uint32_t SLIDE_MS    = 260;  // in/out animation length
constexpr uint32_t BAR_W       = 5;    // accent bar width

constexpr uint32_t CARD_BG     = 0xFF1E1E24;  // dark card body
constexpr uint32_t CARD_BG2    = 0xFF26262E;  // subtle gradient bottom
constexpr uint32_t TITLE_COL   = 0xFFFFFFFF;
constexpr uint32_t BODY_COL    = 0xFFB8B8C0;

} // namespace

void NotificationManager::EnsureInit() {
    if (__atomic_load_n(&initialized, __ATOMIC_ACQUIRE)) return;
    // fixed storage is zeroed in bss; two racing first calls write the same
    // values. the flag is atomic so the fast path is not a data race.
    for (int i = 0; i < MAX_TOASTS; i++) {
        toasts[i].used  = false;
        toasts[i].phase = PHASE_FREE;
    }
    __atomic_store_n(&initialized, true, __ATOMIC_RELEASE);
}

uint32_t NotificationManager::AccentFor(IconType t) {
    switch (t) {
        case ICON_SUCCESS: return 0xFF34C759;  // green
        case ICON_WARNING: return 0xFFFFCC00;  // amber
        case ICON_ERROR:   return 0xFFFF3B30;  // red
        case ICON_INFO:    return 0xFF0A84FF;  // blue
        default:           return 0xFF0A84FF;
    }
}

const char* NotificationManager::GlyphFor(IconType t) {
    switch (t) {
        case ICON_SUCCESS: return "OK";
        case ICON_WARNING: return "! ";
        case ICON_ERROR:   return "X ";
        case ICON_INFO:    return "i ";
        default:           return "i ";
    }
}

// ui.dnd* are loaded here once, at boot, right after UIConfig::Init() (the same
// place the control center's Focus tile reads ui.dnd). GetSchedule stays a short
// locked copy; the Settings page calls it on open.
void NotificationManager::LoadSettings() {
    int man  = UIConfig::Int("ui.dnd", 0);
    int en   = UIConfig::Int("ui.dnd.sched", 0);
    int from = UIConfig::Int("ui.dnd.from", 22 * 60);
    int to   = UIConfig::Int("ui.dnd.to", 7 * 60);
    int err  = UIConfig::Int("ui.dnd.errors", 1);
    if (from < 0) from = 0;
    if (from > 1439) from = 1439;
    if (to < 0) to = 0;
    if (to > 1439) to = 1439;
    SpinLockGuard g(g_nt_lock);
    g_manual = man != 0;
    g_sched.enabled = en != 0;
    g_sched.from_min = from;
    g_sched.to_min = to;
    g_sched.allow_errors = err != 0;
}

void NotificationManager::SetDoNotDisturb(bool on) {
    NotificationManager::Schedule s;
    { SpinLockGuard g(g_nt_lock); s = g_sched; }
    bool quiet = quiet_now(s);   // the clock read stays outside the lock

    bool changed;
    {
        SpinLockGuard g(g_nt_lock);
        changed = g_manual != on;
        if (changed) {
            g_manual = on;
            // a fresh focus session starts an empty held count, unless quiet
            // hours already made do-not-disturb effective.
            if (on && !quiet) g_held_total = 0;
        }
    }
    if (!changed) return;

    // persisted after unlocking: UIConfig::Save writes the kfs.
    UIConfig::SetInt("ui.dnd", on ? 1 : 0, false);
    UIConfig::Save();
    Graphics::MarkUIDirty();   // the menu bar moon and the control center tile

    if (on || quiet) return;   // still effectively on: keep the held posts.

    HeldPost replay[REPLAY_MAX];
    int n = 0;
    {
        SpinLockGuard g(g_nt_lock);
        int total = g_held_total;
        int stored = total < HELD_RING ? total : HELD_RING;
        n = stored < REPLAY_MAX ? stored : REPLAY_MAX;
        for (int k = 0; k < n; k++) replay[k] = g_held[(total - 1 - k) % HELD_RING];
        g_held_total = 0;
    }
    // oldest of the replayed ones first, so the newest ends on top. the rows are
    // already in the history (held=1), so show them without recording again.
    for (int k = n - 1; k >= 0; k--)
        PostImpl(replay[k].app, replay[k].title, replay[k].body,
                 replay[k].icon, replay[k].duration_ms, false);
}

bool NotificationManager::DoNotDisturb() {
    bool manual;
    NotificationManager::Schedule s;
    { SpinLockGuard g(g_nt_lock); manual = g_manual; s = g_sched; }
    return manual || quiet_now(s);   // EFFECTIVE: the switch or quiet hours now.
}

bool NotificationManager::DoNotDisturbManual() {
    SpinLockGuard g(g_nt_lock);
    return g_manual;
}

void NotificationManager::GetSchedule(Schedule* out) {
    if (!out) return;
    SpinLockGuard g(g_nt_lock);
    *out = g_sched;
}

void NotificationManager::SetSchedule(const Schedule& s) {
    NotificationManager::Schedule c = s;
    if (c.from_min < 0) c.from_min = 0;
    if (c.from_min > 1439) c.from_min = 1439;
    if (c.to_min < 0) c.to_min = 0;
    if (c.to_min > 1439) c.to_min = 1439;
    { SpinLockGuard g(g_nt_lock); g_sched = c; }
    // persisted after unlocking.
    UIConfig::SetInt("ui.dnd.sched",  c.enabled ? 1 : 0, false);
    UIConfig::SetInt("ui.dnd.from",   c.from_min, false);
    UIConfig::SetInt("ui.dnd.to",     c.to_min, false);
    UIConfig::SetInt("ui.dnd.errors", c.allow_errors ? 1 : 0, false);
    UIConfig::Save();
    Graphics::MarkUIDirty();   // quiet hours can flip the effective state now
}

int NotificationManager::HistoryCount() {
    SpinLockGuard g(g_nt_lock);
    return g_hist_count;
}

bool NotificationManager::HistoryGet(int i, Record* out) {
    if (!out) return false;
    SpinLockGuard g(g_nt_lock);
    if (i < 0 || i >= g_hist_count) return false;
    *out = g_hist[i];
    return true;
}

void NotificationManager::HistoryClear() {
    {
        SpinLockGuard g(g_nt_lock);
        g_hist_count = 0;
    }
    Graphics::MarkUIDirty();   // the unseen badge
}

int NotificationManager::UnseenCount() {
    SpinLockGuard g(g_nt_lock);
    int n = 0;
    for (int i = 0; i < g_hist_count; i++) if (!g_hist[i].seen) n++;
    return n;
}

void NotificationManager::MarkAllSeen() {
    {
        SpinLockGuard g(g_nt_lock);
        for (int i = 0; i < g_hist_count; i++) g_hist[i].seen = true;
    }
    Graphics::MarkUIDirty();   // clear the menu bar badge
}

int NotificationManager::HeldCount() {
    SpinLockGuard g(g_nt_lock);
    return g_held_total;
}

void NotificationManager::PostFrom(const char* app, const char* title, const char* body,
                                   int icon_type, uint32_t duration_ms) {
    PostImpl(app, title, body, icon_type, duration_ms, true);
}

void NotificationManager::PostImpl(const char* app, const char* title, const char* body,
                                   int icon_type, uint32_t duration_ms, bool record) {
    EnsureInit();
    if (!app || !app[0]) app = "Kurono";
    if (!title) title = "";
    if (!body) body = "";

    IconType icon = ICON_INFO;
    if (icon_type >= ICON_INFO && icon_type <= ICON_ERROR) icon = (IconType)icon_type;
    if (duration_ms == 0) duration_ms = 3000;  // sane default

    NotificationManager::Schedule s;
    { SpinLockGuard g(g_nt_lock); s = g_sched; }
    // the clock is read outside the lock: a post racing a schedule edit can only
    // see the old or the new window, never half of both.
    bool quiet = quiet_now(s);
    uint32_t wall  = wall_seconds();
    uint32_t now_ms = Timer::GetRealMs();

    {
        SpinLockGuard g(g_nt_lock);
        bool dnd  = g_manual || quiet;   // EFFECTIVE state
        // "let errors through" shows ICON_ERROR posts even under dnd.
        bool show = !dnd || (icon == ICON_ERROR && s.allow_errors);
        bool held = dnd && !show;
        if (record) history_push_locked(app, title, body, (int)icon, held, wall);

        if (show) {
            // find a free slot; if full, evict the oldest holding/incoming one.
            int slot = -1;
            for (int i = 0; i < MAX_TOASTS; i++) {
                if (!toasts[i].used) { slot = i; break; }
            }
            if (slot < 0) {
                uint32_t oldest = 0xFFFFFFFFu;
                for (int i = 0; i < MAX_TOASTS; i++) {
                    if (toasts[i].born_ms <= oldest) { oldest = toasts[i].born_ms; slot = i; }
                }
                if (slot < 0) slot = 0;
            }
            Toast& tt = toasts[slot];
            tt.used        = true;
            tt.phase       = PHASE_IN;
            tt.icon        = icon;
            tt.duration_ms = duration_ms;
            tt.born_ms     = now_ms;
            copy_str(tt.title, title, TITLE_CAP);
            copy_str(tt.body,  body,  BODY_CAP);
        } else {
            // focus mode: hold it quietly, shown again when dnd ends.
            HeldPost& h = g_held[g_held_total % HELD_RING];
            copy_str(h.app,   app,   (int)sizeof(h.app));
            copy_str(h.title, title, (int)sizeof(h.title));
            copy_str(h.body,  body,  (int)sizeof(h.body));
            h.icon = (int)icon;
            h.duration_ms = duration_ms;
            g_held_total++;
        }
    }

    g_tbox_valid = false;
    // a freshly-posted (or held) notification changes the screen: the gui loop
    // paints it, the control center shows the held count, the bar the badge.
    // kept outside the lock - MarkUIDirty is the only side effect.
    Graphics::MarkUIDirty();
}

void NotificationManager::Post(const char* title, const char* body, int icon_type, uint32_t duration_ms) {
    PostFrom("Kurono", title, body, icon_type, duration_ms);
}

void NotificationManager::Tick() {
    EnsureInit();
    uint32_t now = Timer::GetRealMs();
    SpinLockGuard g(g_nt_lock);   // advances the phases Post may be filling.
    for (int i = 0; i < MAX_TOASTS; i++) {
        Toast& tt = toasts[i];
        if (!tt.used) continue;
        uint32_t age = now - tt.born_ms;  // wrap-safe unsigned delta
        switch (tt.phase) {
            case PHASE_IN:
                if (age >= SLIDE_MS) { tt.phase = PHASE_HOLD; tt.born_ms = now; }
                break;
            case PHASE_HOLD:
                if (age >= tt.duration_ms) { tt.phase = PHASE_OUT; tt.born_ms = now; }
                break;
            case PHASE_OUT:
                if (age >= SLIDE_MS) { tt.used = false; tt.phase = PHASE_FREE; }
                break;
            default:
                tt.used = false; tt.phase = PHASE_FREE;
                break;
        }
    }
}

void NotificationManager::Clear() {
    EnsureInit();
    SpinLockGuard g(g_nt_lock);
    for (int i = 0; i < MAX_TOASTS; i++) {
        toasts[i].used  = false;
        toasts[i].phase = PHASE_FREE;
    }
    g_tbox_valid = false;
}

void NotificationManager::Withdraw(const char* title) {
    EnsureInit();
    SpinLockGuard g(g_nt_lock);
    for (int i = 0; i < MAX_TOASTS; i++) {
        if (!toasts[i].used || toasts[i].phase == PHASE_OUT) continue;
        int k = 0;
        while (k < TITLE_CAP - 1 && title[k] && toasts[i].title[k] == title[k]) k++;
        if (k == TITLE_CAP - 1 || (!title[k] && !toasts[i].title[k])) { toasts[i].phase = PHASE_OUT; toasts[i].born_ms = Timer::GetRealMs(); }
    }
    g_tbox_valid = false;
}

bool NotificationManager::Overlaps(int x, int y, int w, int h) {
    EnsureInit();
    const uint32_t now = Timer::GetRealMs();
    int live = 0;
    bool moving = false;
    {
        SpinLockGuard g(g_nt_lock);
        for (int i = 0; i < MAX_TOASTS; i++) {
            const Toast& t = toasts[i];
            if (!t.used) continue;
            live++;
            if (t.phase != PHASE_HOLD || now - t.born_ms >= t.duration_ms) moving = true;
        }
    }
    if (!live) return false;
    if (!g_tbox_valid || g_tbox_live != live || moving) return true;
    for (int i = 0; i < g_tbox_n && i < 8; i++) {
        if (!g_tbox_on[i] || g_tbox[i][2] <= 0 || g_tbox[i][3] <= 0) continue;
        if (g_tbox[i][0] < x + w && g_tbox[i][0] + g_tbox[i][2] > x &&
            g_tbox[i][1] < y + h && g_tbox[i][1] + g_tbox[i][3] > y) return true;
    }
    return false;
}

int NotificationManager::ActiveCount() {
    EnsureInit();
    SpinLockGuard g(g_nt_lock);
    int n = 0;
    for (int i = 0; i < MAX_TOASTS; i++) if (toasts[i].used) n++;
    return n;
}

bool NotificationManager::NeedsFrames() {
    EnsureInit();
    const uint32_t now = Timer::GetRealMs();
    bool moving = false;
    uint32_t due = 0;
    {
        SpinLockGuard g(g_nt_lock);
        for (int i = 0; i < MAX_TOASTS; i++) {
            const Toast& t = toasts[i];
            if (!t.used) continue;
            if (t.phase != PHASE_HOLD || now - t.born_ms >= t.duration_ms) { moving = true; continue; }
            const uint32_t end = t.born_ms + t.duration_ms;
            if (!due || (int32_t)(end - due) < 0) due = end;
        }
    }
    if (!moving && due) Graphics::RequestFrameAt(due);
    return moving;
}

// only a toast that moved, fades, changed or left marks its old and new place.
// marking at rest would be damage for the next frame, adding a pass and redrawing
// its shadow and text every refresh; kurono.gfx.exact=0 marks at rest again.
struct Shown { int x, y, w, h; uint32_t sig; };
static Shown g_shown[8], g_seen[8];
static uint32_t g_shown_seq = 0;
static bool toast_quiet() { return FrameCost::g_exact && Graphics::ScissorEnabled(); }
static void toast_mark(int slot, int x, int y, int w, int h, uint32_t sig) {
    if (!toast_quiet() || slot >= 8) Graphics::MarkDirty(x, y, w, h);
    if (slot < 8) g_seen[slot] = Shown{ x, y, w, h, sig };
    if (slot >= 0 && slot < 8) { g_tbox[slot][0] = x; g_tbox[slot][1] = y; g_tbox[slot][2] = w; g_tbox[slot][3] = h; g_tbox_on[slot] = true; }
}
static uint32_t toast_sig(const char* a, const char* b, int icon, int alpha) {
    uint32_t v = 2166136261u ^ (uint32_t)(icon * 257 + alpha);
    for (; *a; a++) v = (v ^ (uint8_t)*a) * 16777619u;
    for (; *b; b++) v = (v ^ (uint8_t)*b) * 16777619u;
    return (v ^ Theme::Generation()) * 16777619u;
}
// once per frame, after the cards of the first pass
static void toast_changes() {
    if (!toast_quiet()) { for (int i = 0; i < 8; i++) g_shown[i] = g_seen[i]; return; }
    if (g_shown_seq == WindowManager::FrameSeq()) return;
    g_shown_seq = WindowManager::FrameSeq();
    for (int i = 0; i < 8; i++) {
        const Shown& a = g_shown[i]; const Shown& b = g_seen[i];
        if (a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h && a.sig == b.sig) continue;
        if (a.w) Graphics::MarkDirty(a.x, a.y, a.w, a.h);
        if (b.w) Graphics::MarkDirty(b.x, b.y, b.w, b.h);
        g_shown[i] = b;
    }
}

void NotificationManager::Render() {
    g_tbox_valid = false;
    g_tbox_n = 0;
    for (int i = 0; i < 8; i++) g_tbox_on[i] = false;
    for (int i = 0; i < 8; i++) g_seen[i] = Shown{};
    struct Changes { ~Changes() { toast_changes(); } } changes;   // on every way out
    EnsureInit();
    Tick();

    // the gui thread must not draw while a Post on another cpu fills a slot:
    // copy the five slots once, then draw from the copy unlocked.
    Toast snap[MAX_TOASTS];
    {
        SpinLockGuard g(g_nt_lock);
        for (int i = 0; i < MAX_TOASTS; i++) snap[i] = toasts[i];
    }

    int screen_w = Graphics::GetWidth();
    // multi-monitor: toasts slide in at the primary output's right edge
    if (Outputs::Multi()) {
        const Output* po = Outputs::Get(0);
        if (po && po->connected && po->w > 0) screen_w = po->x + po->w;
    }
    if (screen_w <= 0) return;
    const int rest_x = screen_w - CARD_W - MARGIN_X;   // settled left edge
    const int off_x  = screen_w + 8;                   // fully off-screen right
    uint32_t now = Timer::GetRealMs();

    if (Theme::Active()) {
        int sh = Graphics::GetHeight(), ox = 0, oy = 0;
        if (Outputs::Multi()) {
            const Output* po = Outputs::Get(0);
            if (po && po->connected) { ox = po->x; oy = po->y; screen_w = po->w; sh = po->h; }
        }
        auto area = Theme::WorkArea(screen_w,sh);
        auto where = Theme::Cur().toast;
        bool bottom = where == Theme::Toast::BottomRight;
        bool center = where == Theme::Toast::TopCenter;
        bool reduce = UIConfig::Bool("compositor.reduced_motion",false);
        int w = area.w < 390 ? area.w-28 : 362;
        int h = area.h < 430 ? (area.h-60)/MAX_TOASTS : 74;
        if (w < 160 || h < 1) return;
        int x = ox+area.x+(center ? (area.w-w)/2 : area.w-w-14);
        int pos = 12;
        int live = 0;
        for (auto& tt : snap) {
            if (!tt.used) continue;
            live++;
            float t = Animation::EaseMs(now-tt.born_ms,SLIDE_MS,Animation::EaseOutCubic);
            float opacity = tt.phase == PHASE_IN ? t : tt.phase == PHASE_OUT ? 1-t : 1;
            int y = oy+area.y+(bottom ? area.h-h-pos : pos);
            int travel = reduce ? 0 : (int)(14*(1-opacity));
            if (!Graphics::OutsidePass(x-56,y-60,w+112,h+146))   // half a millisecond of shadow and text per pass
                ThemeShell::Toast(x,y+(bottom ? travel : -travel),w,h,(int)tt.icon,tt.title,tt.body,(int)(255*opacity));
            toast_mark((int)(&tt-snap),x-56,y-60,w+112,h+146,toast_sig(tt.title,tt.body,(int)tt.icon,(int)(255*opacity)));
            pos += (int)((h+9)*(tt.phase == PHASE_OUT ? opacity : 1));
        }
        g_tbox_n = MAX_TOASTS; g_tbox_live = live; g_tbox_valid = true;
        return;
    }
    if (UIStyle::Modern()) {
        // modern: glass cards under the menu bar that glide in a short way
        // from the right while fading in, and drift back out. the stack
        // closes up smoothly when one leaves.
        const int MW = 344, MH = 66, MG = 10;
        const int mrest = screen_w - MW - 14;
        int top = Taskbar::TopInset() + 12;
        float slot_y = 0.0f;
        int live = 0;
        for (int i = 0; i < MAX_TOASTS; i++) {
            Toast& tt = snap[i];
            if (!tt.used) continue;
            live++;
            uint32_t age = now - tt.born_ms;
            float p = 1.0f;          // presence 0..1
            float dx = 0.0f;
            if (tt.phase == PHASE_IN) {
                float e = Animation::EaseMs(age, SLIDE_MS, Animation::EaseOutCubic);
                p = e;
                // a little overshoot as it settles, from 56 px out
                float bt = Animation::Clamp01((float)age / (float)SLIDE_MS) - 1.0f;
                float b = 1.0f + 2.2f * bt * bt * bt + 1.2f * bt * bt;   // ease-out-back
                dx = 56.0f * (1.0f - b);
            } else if (tt.phase == PHASE_OUT) {
                float e = Animation::EaseMs(age, SLIDE_MS, Animation::EaseInOut);
                p = 1.0f - e;
                dx = 40.0f * e;
            }
            int a = (int)(255.0f * Animation::Clamp01(p));
            int ty = top + (int)(slot_y + 0.5f);
            int kind = tt.icon == ICON_SUCCESS ? 1 : tt.icon == ICON_WARNING ? 2 : tt.icon == ICON_ERROR ? 3 : 0;
            if (!toast_quiet() || !Graphics::OutsidePass(mrest - 30, ty - 30, MW + 90, MH + 70))
                MDraw::Toast(mrest + (int)dx, ty, MW, MH, kind, tt.title, tt.body, a);
            toast_mark(i, mrest - 30, ty - 30, MW + 90, MH + 70, toast_sig(tt.title, tt.body, kind, a) ^ (uint32_t)(int)dx);
            // a leaving card gives its slot back as it fades, so the ones
            // below slide up instead of jumping
            slot_y += (float)(MH + MG) * (tt.phase == PHASE_OUT ? Animation::Clamp01(p) : 1.0f);
        }
        g_tbox_n = MAX_TOASTS; g_tbox_live = live; g_tbox_valid = true;
        return;
    }

    // stack live cards top-down in slot order.
    int row = 0, live = 0;
    for (int i = 0; i < MAX_TOASTS; i++) {
        Toast& tt = snap[i];
        if (!tt.used) continue;
        live++;

        uint32_t age = now - tt.born_ms;
        int   y = MARGIN_TOP + row * (CARD_H + GAP_Y);
        row++;

        // slide progress + fade alpha from the easing system.
        int     x     = rest_x;
        uint8_t alpha = 255;
        if (tt.phase == PHASE_IN) {
            float p = Animation::EaseMs(age, SLIDE_MS, Animation::EaseOutCubic);
            x     = (int)Animation::Lerp((float)off_x, (float)rest_x, p);
            alpha = (uint8_t)(255.0f * Animation::Clamp01(p));
        } else if (tt.phase == PHASE_OUT) {
            float p = Animation::EaseMs(age, SLIDE_MS, Animation::EaseInOutQuint);
            x     = (int)Animation::Lerp((float)rest_x, (float)off_x, p);
            alpha = (uint8_t)(255.0f * Animation::Clamp01(1.0f - p));
        }

        // crossfade the card colours from transparent->solid against a
        // neutral backdrop so the fade reads even without true alpha.
        uint32_t accent = AccentFor(tt.icon);
        uint32_t bg_top = Animation::LerpColor(0xFF101014, CARD_BG,  alpha);
        uint32_t bg_bot = Animation::LerpColor(0xFF101014, CARD_BG2, alpha);
        uint32_t acc    = Animation::LerpColor(0xFF101014, accent,   alpha);
        uint32_t tcol   = Animation::LerpColor(CARD_BG,    TITLE_COL, alpha);
        uint32_t bcol   = Animation::LerpColor(CARD_BG,    BODY_COL,  alpha);

        if (i >= 0 && i < 8) { g_tbox[i][0] = x - 3; g_tbox[i][1] = y - 3; g_tbox[i][2] = CARD_W + 12; g_tbox[i][3] = CARD_H + 12; g_tbox_on[i] = true; }
        // soft drop shadow, then body, then accent bar.
        Graphics::ApplyShadow(x + 3, y + 4, CARD_W, CARD_H, 0, 2, (uint8_t)(alpha / 3));
        Graphics::FillGradientV(x, y, CARD_W, CARD_H, bg_top, bg_bot);
        Graphics::FillRoundedRect(x, y, CARD_W, CARD_H, CORNER, bg_top);
        Graphics::FillRect(x + 1, y + 8, BAR_W, CARD_H - 16, acc);

        // icon glyph in the accent colour, title + body text.
        int text_x = x + BAR_W + 14;
        Graphics::DrawString(x + BAR_W + 6, y + 10, GlyphFor(tt.icon), acc, bg_top);
        Graphics::DrawString(text_x + 18, y + 10, tt.title, tcol, bg_top);
        if (tt.body[0]) {
            Graphics::DrawString(text_x, y + 38, tt.body, bcol, bg_top);
        }
    }
    g_tbox_n = MAX_TOASTS; g_tbox_live = live; g_tbox_valid = true;
}

// boot self-test: kurono.dndtest=1 / kurono.dndtest=seed.
namespace {

void dt_put(char* d, int cap, int v) {
    char t[12]; int n = 0;
    if (v == 0) t[n++] = '0';
    while (v > 0 && n < 11) { t[n++] = (char)('0' + v % 10); v /= 10; }
    int i = 0;
    while (n > 0 && i < cap - 1) d[i++] = t[--n];
    d[i] = 0;
}
int dt_get(const char* s) {
    int v = 0;
    while (s && *s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); s++; }
    return v;
}
bool dt_is(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

// workers for the concurrent-post phase. Their names decide the scheduler home
// cpu (scheduler.cpp kp_home_for): the first one is the desktop domain, the
// others are the parallel-safe service names, so with kurono.sched=2 (the
// default) these run on different cpus at the same time. the service names are
// borrowed ONLY as a home-cpu key for this boot test: these processes are not
// the real timekeeper/audio/vmhost services and do nothing but post.
volatile int      g_dt_ready = 0;
volatile int      g_dt_go = 0;
volatile int      g_dt_done = 0;
volatile uint32_t g_dt_cpu_mask = 0;
const int DT_WORKERS = 4;
const int DT_POSTS_PER = 6;

template <int IDX>
void dt_worker_entry() {
    __atomic_add_fetch(&g_dt_ready, 1, __ATOMIC_ACQ_REL);
    while (!__atomic_load_n(&g_dt_go, __ATOMIC_ACQUIRE)) Scheduler::SleepMs(1);
    for (int i = 0; i < DT_POSTS_PER; i++) {
        uint32_t c = SMP::CpuIndex() & 31;
        __atomic_or_fetch(&g_dt_cpu_mask, 1u << c, __ATOMIC_RELAXED);
        char title[24];
        dt_put(title, (int)sizeof(title), i);
        NotificationManager::PostFrom("cpu", title, "dndtest", NotificationManager::ICON_INFO, 60000);
    }
    __atomic_add_fetch(&g_dt_done, 1, __ATOMIC_ACQ_REL);
    // a kernel process entry has no exit path (it is seeded as a return into a
    // bare stack), so park here until the machine goes down.
    for (;;) Scheduler::SleepMs(600000);
}

} // namespace

void NotificationManager::BootTestEntry() {
    Scheduler::SleepMs(15000);   // after the desktop, dbus and the net are up
    int fails = 0;
    auto fail = [&](const char* why) {
        fails++;
        SerialLogger::Log("[dndtest] FAIL "); SerialLogger::Log(why); SerialLogger::Log("\r\n");
    };

    bool orig_manual = NotificationManager::DoNotDisturbManual();
    NotificationManager::Schedule orig;
    NotificationManager::GetSchedule(&orig);

    // a quiet machine for the checks: no schedule, switch off, empty rings.
    NotificationManager::SetSchedule({ false, 0, 0, true });
    NotificationManager::SetDoNotDisturb(false);
    NotificationManager::Clear();
    NotificationManager::HistoryClear();

    // 1: history order (newest first) and the 50 entry cap.
    {
        const int N = NotificationManager::HISTORY_MAX + 12;
        for (int i = 0; i < N; i++) {
            char t[16]; t[0] = 'h'; dt_put(t + 1, (int)sizeof(t) - 1, i);
            NotificationManager::PostFrom("dndtest", t, "b", NotificationManager::ICON_INFO, 60000);
        }
        int c = NotificationManager::HistoryCount();
        if (c != NotificationManager::HISTORY_MAX) fail("history count != HISTORY_MAX");
        int ours = 0, first = -1, prev = -1;
        bool ordered = true, flags_ok = true;
        for (int i = 0; i < c; i++) {
            NotificationManager::Record r;
            if (!NotificationManager::HistoryGet(i, &r) || !dt_is(r.app, "dndtest")) continue;
            int v = dt_get(r.title + 1);
            if (first < 0) first = v;
            if (prev >= 0 && v >= prev) ordered = false;
            if (r.seen || r.held) flags_ok = false;
            prev = v; ours++;
        }
        if (ours < NotificationManager::HISTORY_MAX - 1) fail("history lost its own entries");
        if (first != N - 1) fail("history index 0 is not the newest");
        if (!ordered) fail("history order is not newest first");
        if (!flags_ok) fail("fresh history entries are seen/held");
    }

    // 2: held while dnd is on, the newest 3 replayed when it turns off.
    {
        NotificationManager::Clear();
        NotificationManager::HistoryClear();
        NotificationManager::SetDoNotDisturb(true);
        if (!NotificationManager::DoNotDisturbManual()) fail("switch did not turn on");
        if (!NotificationManager::DoNotDisturb()) fail("effective dnd is off with the switch on");
        for (int i = 0; i < 5; i++) {
            char t[16]; t[0] = 'k'; dt_put(t + 1, (int)sizeof(t) - 1, i);
            NotificationManager::PostFrom("held", t, "b", NotificationManager::ICON_INFO, 60000);
        }
        if (NotificationManager::ActiveCount() != 0) fail("a held post still became a toast");
        if (NotificationManager::HeldCount() != 5) fail("held count != 5");
        int held_rows = 0;
        for (int i = 0; i < NotificationManager::HistoryCount(); i++) {
            NotificationManager::Record r;
            if (NotificationManager::HistoryGet(i, &r) && dt_is(r.app, "held") && r.held) held_rows++;
        }
        if (held_rows != 5) fail("held posts not marked held in history");
        NotificationManager::SetDoNotDisturb(false);
        if (NotificationManager::DoNotDisturb()) fail("effective dnd is still on after the switch off");
        if (NotificationManager::HeldCount() != 0) fail("held count not cleared on replay");
        if (NotificationManager::ActiveCount() != 3) fail("replay did not show the newest 3");
        // the replayed toasts must not be recorded a second time: one history row
        // per post, still marked held.
        int rows_after = 0, held_after = 0;
        for (int i = 0; i < NotificationManager::HistoryCount(); i++) {
            NotificationManager::Record r;
            if (!NotificationManager::HistoryGet(i, &r) || !dt_is(r.app, "held")) continue;
            rows_after++;
            if (r.held) held_after++;
        }
        if (rows_after != 5) fail("switch-off replay duplicated history rows");
        if (held_after != 5) fail("switch-off replay changed the held history rows");
        NotificationManager::Clear();
    }

    // 3: the schedule window, including one that spans midnight (pure minutes).
    {
        NotificationManager::Schedule mid = { true, 22 * 60, 7 * 60, false };
        if (!schedule_matches(mid, 23 * 60 + 30)) fail("22:00-07:00 not active at 23:30");
        if (!schedule_matches(mid, 0))              fail("22:00-07:00 not active at 00:00");
        if (!schedule_matches(mid, 6 * 60 + 59))    fail("22:00-07:00 not active at 06:59");
        if (schedule_matches(mid, 7 * 60))          fail("22:00-07:00 active at 07:00");
        if (schedule_matches(mid, 12 * 60))         fail("22:00-07:00 active at 12:00");
        NotificationManager::Schedule day = { true, 9 * 60, 17 * 60, false };
        if (!schedule_matches(day, 9 * 60))         fail("09:00-17:00 not active at 09:00");
        if (schedule_matches(day, 17 * 60))         fail("09:00-17:00 active at 17:00");
        if (schedule_matches(day, 8 * 60 + 59))     fail("09:00-17:00 active at 08:59");
        NotificationManager::Schedule off = { false, 0, 0, true };
        if (schedule_matches(off, 12 * 60))         fail("a disabled schedule is active");
    }

    // 4: quiet hours make dnd effective and let errors through only when asked.
    {
        DateTime dt = TimeManager::NowLocalDateTime();
        int now_min = (int)dt.h * 60 + (int)dt.m;
        int from = (now_min + 1438) % 1440;   // now - 2 min
        int to   = (now_min + 3) % 1440;      // now + 3 min
        NotificationManager::Schedule q = { true, from, to, true };
        NotificationManager::SetSchedule(q);
        NotificationManager::Clear();
        NotificationManager::HistoryClear();
        if (!NotificationManager::DoNotDisturb()) fail("quiet hours are not effective dnd");
        if (NotificationManager::DoNotDisturbManual()) fail("quiet hours changed the manual switch");
        NotificationManager::PostFrom("quiet", "info", "", NotificationManager::ICON_INFO, 60000);
        if (NotificationManager::ActiveCount() != 0) fail("quiet hours let an info post through");
        if (NotificationManager::HeldCount() != 1) fail("quiet hours did not hold the info post");
        NotificationManager::PostFrom("quiet", "err", "", NotificationManager::ICON_ERROR, 60000);
        if (NotificationManager::ActiveCount() != 1) fail("allow_errors did not show the error");
        if (NotificationManager::HeldCount() != 1) fail("the shown error was also held");
        q.allow_errors = false;
        NotificationManager::SetSchedule(q);
        NotificationManager::Clear();
        NotificationManager::PostFrom("quiet", "err2", "", NotificationManager::ICON_ERROR, 60000);
        if (NotificationManager::ActiveCount() != 0) fail("an error showed with allow_errors off");
        if (NotificationManager::HeldCount() != 2) fail("the error with allow_errors off was not held");
        NotificationManager::SetSchedule({ false, 0, 0, true });
        NotificationManager::SetDoNotDisturb(true);    // clears the held ring
        NotificationManager::SetDoNotDisturb(false);
        NotificationManager::Clear();
    }

    // 5: posts from several cpus at once, then their history is intact.
    {
        NotificationManager::SetDoNotDisturb(false);
        NotificationManager::Clear();
        NotificationManager::HistoryClear();
        __atomic_store_n(&g_dt_ready, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&g_dt_done, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&g_dt_cpu_mask, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&g_dt_go, 0, __ATOMIC_RELEASE);

        int want = (int)SMP::OnlineCount();
        if (want > DT_WORKERS) want = DT_WORKERS;
        if (want < 1) want = 1;
        static const char* names[DT_WORKERS] = { "dndcpu0", "timekeeper", "audio", "vmhost" };
        KernelProcessEntry entries[DT_WORKERS] = {
            dt_worker_entry<0>, dt_worker_entry<1>, dt_worker_entry<2>, dt_worker_entry<3> };
        int spawned = 0;
        for (int i = 0; i < want; i++)
            if (Scheduler::SpawnKernelProcess(names[i], entries[i], PRIO_NORMAL, 16, 64)) spawned++;
        if (spawned != want) fail("could not spawn the post workers");

        uint64_t t0 = Timer::GetRealMs64();
        while (__atomic_load_n(&g_dt_ready, __ATOMIC_ACQUIRE) < spawned) {
            if (Timer::GetRealMs64() - t0 > 5000) { fail("workers did not start"); break; }
            Scheduler::SleepMs(1);
        }
        __atomic_store_n(&g_dt_go, 1, __ATOMIC_RELEASE);
        t0 = Timer::GetRealMs64();
        while (__atomic_load_n(&g_dt_done, __ATOMIC_ACQUIRE) < spawned) {
            if (Timer::GetRealMs64() - t0 > 5000) { fail("workers did not finish"); break; }
            Scheduler::SleepMs(1);
        }

        int expected = spawned * DT_POSTS_PER;
        int got = 0;
        bool rows_ok = true;
        for (int i = 0; i < NotificationManager::HistoryCount(); i++) {
            NotificationManager::Record r;
            if (!NotificationManager::HistoryGet(i, &r) || !dt_is(r.app, "cpu")) continue;
            got++;
            if (r.held || r.seen) rows_ok = false;
            if (!dt_is(r.body, "dndtest")) rows_ok = false;
            for (int k = 0; k < (int)sizeof(r.title); k++) {
                if (!r.title[k]) break;
                if (r.title[k] < '0' || r.title[k] > '9') { rows_ok = false; break; }
            }
        }
        if (got != expected) fail("concurrent posts lost or duplicated in history");
        if (!rows_ok) fail("concurrent history rows are malformed");

        uint32_t mask = __atomic_load_n(&g_dt_cpu_mask, __ATOMIC_ACQUIRE);
        int ncpu = 0;
        for (int b = 0; b < 32; b++) if (mask & (1u << b)) ncpu++;
        SerialLogger::Log("[dndtest] posts from ");
        SerialLogger::LogDec(ncpu); SerialLogger::Log(" cpu(s), ");
        SerialLogger::LogDec(expected); SerialLogger::Log(" posts\r\n");
        if (SMP::OnlineCount() >= 2 && ncpu < 2) fail("posts never ran on a second cpu");
    }

    // leave the machine as it was found.
    NotificationManager::SetSchedule(orig);
    NotificationManager::SetDoNotDisturb(orig_manual);
    NotificationManager::Clear();

    if (fails) {
        SerialLogger::Log("[dndtest] FAIL ");
        SerialLogger::LogDec(fails); SerialLogger::Log(" check(s)\r\n");
    } else {
        SerialLogger::Log("[dndtest] PASS\r\n");
    }
    for (;;) Scheduler::SleepMs(600000);
}

// kurono.dndtest=seed: five sample rows from different apps and the switch on,
// so a Settings screenshot shows the real history.
void NotificationManager::BootSeedEntry() {
    // well before the settings autorun (2 s even with kurono.fastrun=0), so the
    // page's on_show sees the rows.
    Scheduler::SleepMs(500);
    struct Seed { const char* app; const char* title; const char* body; int icon; };
    static const Seed seeds[] = {
        { "Mail",     "New message",        "Ada sent you the build notes",      ICON_INFO },
        { "Firefox",  "Download complete",  "firefox-128.tar.xz is ready",       ICON_SUCCESS },
        { "Music",    "Now playing",        "Aurora - The Long Way",             ICON_INFO },
        { "Software", "Updates ready",      "3 packages can be updated",         ICON_WARNING },
        { "Calendar", "Standup in 10 min",  "Daily sync - Room 2",                ICON_INFO },
    };
    NotificationManager::HistoryClear();
    NotificationManager::SetDoNotDisturb(false);
    NotificationManager::Clear();
    for (int i = 0; i < 5; i++)
        NotificationManager::PostFrom(seeds[i].app, seeds[i].title, seeds[i].body, seeds[i].icon, 60000);
    NotificationManager::SetDoNotDisturb(true);   // the switch on, and saved.
    SerialLogger::Log("[dndtest] seeded 5 notifications, do not disturb on\r\n");
    // same as the test: a kernel process entry must never return.
    for (;;) Scheduler::SleepMs(600000);
}

// kurono.dndtest=fill: a FULL history (HISTORY_MAX rows) and the switch off, so
// the Notifications page and every other Settings page can be checked with the
// largest info table this feature can make.
void NotificationManager::BootFillEntry() {
    Scheduler::SleepMs(500);
    static const char* apps[5] = { "Mail", "Firefox", "Music", "Software", "Calendar" };
    NotificationManager::HistoryClear();
    NotificationManager::SetDoNotDisturb(false);
    NotificationManager::Clear();
    for (int i = 0; i < NotificationManager::HISTORY_MAX; i++) {
        char title[24]; title[0] = '#'; dt_put(title + 1, (int)sizeof(title) - 1, i);
        int icon = (i % 4 == 0) ? NotificationManager::ICON_WARNING : NotificationManager::ICON_INFO;
        NotificationManager::PostFrom(apps[i % 5], title, "fill row", icon, 60000);
    }
    SerialLogger::Log("[dndtest] filled ");
    SerialLogger::LogDec(NotificationManager::HISTORY_MAX);
    SerialLogger::Log(" history rows, do not disturb off\r\n");
    for (;;) Scheduler::SleepMs(600000);
}

// end of file.
