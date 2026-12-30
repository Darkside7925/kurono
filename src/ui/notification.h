#pragma once
#include "../kernel/types.h"

// toast notification manager - top-right stacked cards that slide+fade
// in/out via the animation easing system and auto-dismiss after a timeout.
// fully static / fixed-array backed: no dynamic allocation.

class NotificationManager {
public:
    // accent style for the left bar + icon glyph color.
    enum IconType {
        ICON_INFO    = 0,
        ICON_SUCCESS = 1,
        ICON_WARNING = 2,
        ICON_ERROR   = 3,
    };

    // queue a toast. title/body are copied into a fixed buffer (bounded),
    // so callers may pass transient strings. duration_ms is the time the
    // card stays fully visible (excludes slide animations).
    static void Post(const char* title, const char* body, int icon_type, uint32_t duration_ms);

    // draw all live toasts; call last each frame so they sit topmost.
    // folds timing in (advances lifecycle from Timer::GetRealMs).
    static void Render();

    // optional explicit lifecycle advance; Render() already does this, but
    // the orchestrator may call it separately if it likes.
    static void Tick();

    // drop every active toast immediately.
    static void Clear();
    // removes the toasts with this title, since what they say has become false.
    static void Withdraw(const char* title);

    // focus / do-not-disturb gate: while on, new posts are held instead of
    // shown (a toast already on screen keeps its timer). turning it off shows
    // the most recent held ones again. the control center drives this.
    static void SetDoNotDisturb(bool on);
    static bool DoNotDisturb();
    // posts held since do not disturb was turned on (all of them, even past
    // the replay buffer).
    static int  HeldCount();

    // number of currently-live toasts (for tests/diagnostics).
    static int ActiveCount();
    // true when a resting toast covers any of the screen box; a moving one is
    // always taken to cover it.
    static bool Overlaps(int x, int y, int w, int h);
    // a toast is sliding in or out, or its time is up: the desktop must draw.
    // a resting one only asks for a frame at the end of its time
    // (kurono.gui.rest=0: every frame while any toast is up).
    static bool NeedsFrames();

    // do not disturb and history.
    // every call below is safe from any thread or cpu.
    //
    // Post() is PostFrom("Kurono", ...). app names the sender in the history.
    static void PostFrom(const char* app, const char* title, const char* body, int icon_type, uint32_t duration_ms);

    // DoNotDisturb() above is the EFFECTIVE state: manual switch OR quiet hours
    // active now. DoNotDisturbManual() is the switch alone (ui.dnd).
    static bool DoNotDisturbManual();

    // quiet hours. minutes after local midnight; from > to spans midnight.
    // allow_errors: ICON_ERROR posts are shown even while do not disturb is on.
    // SetSchedule saves ui.dnd.sched / ui.dnd.from / ui.dnd.to / ui.dnd.errors.
    struct Schedule { bool enabled; int from_min; int to_min; bool allow_errors; };
    static void GetSchedule(Schedule* out);
    static void SetSchedule(const Schedule& s);

    // history: the last HISTORY_MAX posts (shown or held), index 0 = newest.
    static const int HISTORY_MAX = 50;
    struct Record {
        char     app[24];
        char     title[48];
        char     body[128];
        int      icon;       // IconType
        uint32_t time;       // unix seconds, utc (0 if the clock is unknown)
        bool     seen;       // false until MarkAllSeen()
        bool     held;       // arrived while do not disturb was on
    };
    static int  HistoryCount();
    static bool HistoryGet(int i, Record* out);   // copies; false if i is out of range
    static void HistoryClear();
    static int  UnseenCount();
    static void MarkAllSeen();

    // kernel side. LoadSettings() reads ui.dnd* once, at boot right
    // after UIConfig::Init(); BootTestEntry/BootSeedEntry/BootFillEntry are the
    // kurono.dndtest=1 / =seed / =fill boot self-tests.
    static void LoadSettings();
    static void BootTestEntry();
    static void BootSeedEntry();
    static void BootFillEntry();   // 50 rows, switch off: a full history to test the pages

private:
    static const int MAX_TOASTS = 5;
    static const int TITLE_CAP  = 48;
    static const int BODY_CAP   = 128;

    // lifecycle phase of a single toast.
    enum Phase {
        PHASE_FREE = 0,   // slot unused
        PHASE_IN,         // sliding in
        PHASE_HOLD,       // fully visible, counting down
        PHASE_OUT,        // sliding out, then freed
    };

    struct Toast {
        bool     used;
        Phase    phase;
        IconType icon;
        char     title[TITLE_CAP];
        char     body[BODY_CAP];
        uint32_t born_ms;       // when current phase began (real ms)
        uint32_t duration_ms;   // hold duration requested by caller
    };

    static Toast  toasts[MAX_TOASTS];
    static bool   initialized;

    // the real post: record=false is the dnd switch-off replay, whose rows are
    // already in the history (held=1), so it must not add them again.
    static void   PostImpl(const char* app, const char* title, const char* body,
                           int icon_type, uint32_t duration_ms, bool record);

    static void   EnsureInit();
    static uint32_t AccentFor(IconType t);
    static const char* GlyphFor(IconType t);
};

// end of file.
