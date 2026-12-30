// the Clock app on libkurono-ui: alarms, timers, a stopwatch and a world clock. This one file builds
// into the kernel (kui kernel backend) and as the ring-3 program /system/apps/clock
// (KUI_BACKEND_WAYLAND). Everything that is not drawing goes through clock_api.h. The alarm service in
// the kernel keeps the alarms and timers running with this app closed.
#include "clock.h"
#include "clock_api.h"
#include "../kui/kui.h"

namespace {

typedef kui::Canvas Cv;
typedef uint32_t U32;
using ClockApi::Alarm;
using ClockApi::TimerInfo;
using ClockApi::WorldCity;
using ClockApi::NowInfo;

// sin(i * 6 degrees) * 1000, the analog face needs no libm (clock-sn)
const int SIN60[60] = {
    0,105,208,309,407,500,588,669,743,809,866,914,951,978,995,1000,995,978,951,914,866,809,743,669,588,500,407,309,208,105,
    0,-105,-208,-309,-407,-500,-588,-669,-743,-809,-866,-914,-951,-978,-995,-1000,-995,-978,-951,-914,-866,-809,-743,-669,-588,-500,-407,-309,-208,-105
};

const char* const kDayShort[7] = { "Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun" };
const char* const kDayChip[7]  = { "Mo", "Tu", "We", "Th", "Fr", "Sa", "Su" };
const char* const kToneName[3] = { "Gentle", "Classic", "Urgent" };
const int kSnoozeOpts[4] = { 5, 9, 15, 20 };
const int kPresetMin[4] = { 1, 5, 10, 15 };

enum Tab { T_ALARMS = 0, T_TIMERS, T_STOPWATCH, T_WORLD };
const char* const kTabName[4] = { "Alarms", "Timers", "Stopwatch", "World Clock" };

enum Act {
    A_NONE = 0, A_TAB,
    A_ALARM_ADD, A_ALARM_OPEN, A_ALARM_TOGGLE,
    A_ED_TIME, A_ED_FIELD, A_ED_DAY, A_ED_TONE, A_ED_SNOOZE, A_ED_LABEL, A_ED_SAVE, A_ED_CANCEL, A_ED_DELETE,
    A_TM_PRESET, A_TM_CUSTOM, A_TM_PAUSE, A_TM_DEL,
    A_TC_STEP, A_TC_TONE, A_TC_LABEL, A_TC_START, A_TC_CANCEL,
    A_SW_MAIN, A_SW_SIDE,
    A_W_ADD, A_W_DEL, A_W_DST, A_W_PICK, A_W_CANCEL, A_W_SEARCH,
};

// field ids for the text field that has the keyboard (clock-sn)
enum Field { F_NONE = 0, F_ALARM_LABEL, F_SEARCH, F_TIMER_LABEL };

// tiny string helpers: no libc in the kernel build (clock-sn)
void scopy(char* d, const char* s, int cap) {
    int i = 0;
    if (s) while (s[i] && i < cap - 1) { d[i] = s[i]; i++; }
    d[i] = 0;
}
int slen(const char* s) { int n = 0; while (s[n]) n++; return n; }
char* put_s(char* p, const char* s) { while (*s) *p++ = *s++; return p; }
char* put_i(char* p, int v) {
    if (v < 0) { *p++ = '-'; v = -v; }
    char t[12]; int n = 0;
    do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v && n < 11);
    while (n) *p++ = t[--n];
    return p;
}
char* put_2(char* p, int v) { if (v < 0) v = 0; *p++ = (char)('0' + (v / 10) % 10); *p++ = (char)('0' + v % 10); return p; }
char lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }
bool contains_ci(const char* hay, const char* needle) {
    int hl = slen(hay), nl = slen(needle);
    if (!nl) return true;
    for (int i = 0; i + nl <= hl; i++) {
        int j = 0;
        while (j < nl && lower(hay[i + j]) == lower(needle[j])) j++;
        if (j == nl) return true;
    }
    return false;
}
int iabs(int v) { return v < 0 ? -v : v; }

// "UTC+5:30", "UTC-8", "UTC" (clock-sn)
void fmt_utc(char* b, int minutes) {
    char* p = put_s(b, "UTC");
    if (minutes != 0) {
        *p++ = minutes < 0 ? '-' : '+';
        int a = iabs(minutes);
        p = put_i(p, a / 60);
        if (a % 60) { *p++ = ':'; p = put_2(p, a % 60); }
    }
    *p = 0;
}
// "2 h ahead", "5 h 30 min behind", "same time" (clock-sn)
void fmt_diff(char* b, int minutes) {
    if (minutes == 0) { scopy(b, "same time", 24); return; }
    char* p = b;
    int a = iabs(minutes);
    p = put_i(p, a / 60);
    p = put_s(p, " h");
    if (a % 60) { *p++ = ' '; p = put_i(p, a % 60); p = put_s(p, " min"); }
    p = put_s(p, minutes < 0 ? " behind" : " ahead");
    *p = 0;
}
// "in 7 h 12 min" (clock-sn)
void fmt_in(char* b, int secs) {
    char* p = put_s(b, "in ");
    if (secs < 60) p = put_s(p, "less than a minute");
    else if (secs >= 86400) { p = put_i(p, secs / 86400); p = put_s(p, " d "); p = put_i(p, (secs % 86400) / 3600); p = put_s(p, " h"); }
    else if (secs >= 3600) { p = put_i(p, secs / 3600); p = put_s(p, " h "); p = put_i(p, (secs % 3600) / 60); p = put_s(p, " min"); }
    else { p = put_i(p, secs / 60); p = put_s(p, " min"); }
    *p = 0;
}
void fmt_days(char* b, int cap, int mask) {
    if (mask == 0) { scopy(b, "Once", cap); return; }
    if (mask == 0x7F) { scopy(b, "Every day", cap); return; }
    if (mask == 0x1F) { scopy(b, "Weekdays", cap); return; }
    if (mask == 0x60) { scopy(b, "Weekends", cap); return; }
    char* p = b;
    bool first = true;
    for (int i = 0; i < 7; i++) {
        if (!(mask & (1 << i))) continue;
        if (!first) p = put_s(p, ", ");
        p = put_s(p, kDayShort[i]);
        first = false;
    }
    *p = 0;
}
// timer / stopwatch readout: "MM:SS" or "H:MM:SS", with .cc for the stopwatch (clock-sn)
void fmt_clock(char* b, int ms, bool hundredths) {
    if (ms < 0) ms = 0;
    int cs = (ms / 10) % 100, s = (ms / 1000) % 60, m = (ms / 60000) % 60, h = ms / 3600000;
    char* p = b;
    if (h) { p = put_i(p, h); *p++ = ':'; }
    p = put_2(p, m); *p++ = ':'; p = put_2(p, s);
    if (hundredths) { *p++ = '.'; p = put_2(p, cs); }
    *p = 0;
}
// "5 min timer", "1:30:00 timer", "45 s timer" (clock-sn)
void fmt_timer_name(char* b, int total_ms) {
    int s = total_ms / 1000;
    char* p = b;
    if (s >= 3600) { p = put_i(p, s / 3600); *p++ = ':'; p = put_2(p, (s % 3600) / 60); *p++ = ':'; p = put_2(p, s % 60); }
    else if (s >= 60 && s % 60 == 0) { p = put_i(p, s / 60); p = put_s(p, " min"); }
    else if (s >= 60) { p = put_i(p, s / 60); p = put_s(p, " min "); p = put_i(p, s % 60); p = put_s(p, " s"); }
    else { p = put_i(p, s); p = put_s(p, " s"); }
    p = put_s(p, " timer");
    *p = 0;
}

const U32 C_GREEN = 0xFF30D158, C_RED = 0xFFFF453A, C_ORANGE = 0xFFFF9F0A;

struct Hit { int x, y, w, h, act, arg; bool body; };

struct TimerDisp { int id; int last_rem; U32 base_ms; int state; };

struct ClockApp : kui::AppHandler {
    // live data, refreshed from the service
    NowInfo now = {};
    Alarm alarms[ClockApi::MAX_ALARMS];   int n_alarms = 0;
    TimerInfo timers[ClockApi::MAX_TIMERS]; int n_timers = 0;
    WorldCity cities[ClockApi::MAX_CITIES]; int n_cities = 0;
    TimerDisp tdisp[ClockApi::MAX_TIMERS];
    int tick_id = 0;
    U32 refresh_ms = 0;
    U32 last_sig = 0;

    // view state
    int tab = T_ALARMS;
    int scroll = 0, max_scroll = 0;
    bool ed_open = false, ed_new = false;      // alarm editor
    Alarm ed = {};
    int ed_focus = 0;                          // 0 hour, 1 minute
    int ed_typed = 0;                          // digits typed into the focused time box
    bool tc_open = false;                      // custom timer
    int tc_h = 0, tc_m = 10, tc_s = 0, tc_tone = 0, tc_focus = 1;
    char tlabel[32] = {};
    bool pick_open = false;                    // world city picker
    char search[32] = {};
    int field = F_NONE;
    U32 caret_ms = 0;

    // stopwatch (the only state that lives in the app)
    bool sw_run = false;
    U32 sw_t0 = 0;
    int sw_acc = 0;
    int laps[99]; int n_laps = 0;

    // hit rects of the last frame, hover
    Hit hits[220]; int n_hit = 0;
    int body_y = 60;
    int hov_act = 0, hov_arg = 0;
    int mx = -1, my = -1;

    // theme colours of this frame
    kui::Canvas* cv = nullptr;
    const kui::Palette* P = nullptr;
    U32 col_bg = 0, col_card = 0, col_card2 = 0, col_text = 0, col_text2 = 0, col_accent = 0;
    int W = 0, H = 0, M = 20;

    // data
    void Refresh() {
        ClockApi::Now(&now);
        n_alarms = ClockApi::AlarmList(alarms, ClockApi::MAX_ALARMS);
        n_timers = ClockApi::TimerList(timers, ClockApi::MAX_TIMERS);
        n_cities = ClockApi::WorldList(cities, ClockApi::MAX_CITIES);
    }

    int SwElapsed() const {
        return sw_acc + (sw_run ? (int)(kui::NowMs() - sw_t0) : 0);
    }

    // a running timer's remaining time, smoothed between two snapshots (clock-sn)
    int TimerRemaining(const TimerInfo& t) {
        U32 nowms = kui::NowMs();
        TimerDisp* d = nullptr;
        for (int i = 0; i < ClockApi::MAX_TIMERS; i++) if (tdisp[i].id == t.id) { d = &tdisp[i]; break; }
        if (!d) {
            for (int i = 0; i < ClockApi::MAX_TIMERS; i++) if (tdisp[i].id == 0) { d = &tdisp[i]; break; }
            if (!d) d = &tdisp[0];
            d->id = t.id; d->last_rem = -1; d->state = 0; d->base_ms = nowms;
        }
        if (t.state != ClockApi::TIMER_RUNNING) { d->last_rem = t.remaining_ms; d->state = t.state; d->base_ms = nowms; return t.remaining_ms; }
        if (d->state != ClockApi::TIMER_RUNNING || d->last_rem != t.remaining_ms) {
            d->last_rem = t.remaining_ms; d->state = t.state; d->base_ms = nowms;
        }
        int r = d->last_rem - (int)(nowms - d->base_ms);
        if (r < 0) r = 0;
        return r;
    }

    // drawing helpers
    void AddHit(int x, int y, int w, int h, int act, int arg, bool body = true) {
        if (n_hit >= 220) return;
        Hit& k = hits[n_hit++];
        k.x = x; k.y = y; k.w = w; k.h = h; k.act = act; k.arg = arg; k.body = body;
    }
    bool Hov(int act, int arg) const { return hov_act == act && hov_arg == arg; }
    int HitAt(int px, int py) const {
        for (int i = n_hit - 1; i >= 0; i--) {
            const Hit& k = hits[i];
            if (px < k.x || px >= k.x + k.w || py < k.y || py >= k.y + k.h) continue;
            if (k.body && py < body_y) continue;
            return i;
        }
        return -1;
    }

    // text at a vertical centre line (clock-sn)
    int TX(int x, int cy, int px, const char* s, U32 col, bool bold = false) {
        return cv->Text(x, cy - (px * 6) / 10, bold ? kui::Face::SansBold : kui::Face::Sans, (float)px, s, col);
    }
    int TW(int px, const char* s, bool bold = false) {
        return kui::MeasureWidth(bold ? kui::Face::SansBold : kui::Face::Sans, (float)px, s);
    }
    void TC(int cx, int cy, int px, const char* s, U32 col, bool bold = false) {
        TX(cx - TW(px, s, bold) / 2, cy, px, s, col, bold);
    }
    void TR(int rx, int cy, int px, const char* s, U32 col, bool bold = false) {
        TX(rx - TW(px, s, bold), cy, px, s, col, bold);
    }
    // a readout where every digit owns the same cell, so a ticking time does not shimmer (clock-sn)
    int DigitsW(int px, const char* s, bool bold) {
        int dw = TW(px, "0", bold) + 1, total = 0;
        for (int i = 0; s[i]; i++) {
            char c = s[i];
            total += (c == ':' || c == '.') ? (TW(px, ":", bold) + 2) : dw;
        }
        return total;
    }
    void Digits(int cx, int cy, int px, const char* s, U32 col, bool bold = true) {
        int dw = TW(px, "0", bold) + 1;
        int x = cx - DigitsW(px, s, bold) / 2;
        for (int i = 0; s[i]; i++) {
            char t[2] = { s[i], 0 };
            if (s[i] == ':' || s[i] == '.') {
                int cw = TW(px, ":", bold) + 2;
                TX(x + (cw - TW(px, t, bold)) / 2, cy, px, t, col, bold);
                x += cw;
            } else {
                TX(x + (dw - TW(px, t, bold)) / 2, cy, px, t, col, bold);
                x += dw;
            }
        }
    }

    // a clock time honouring ui.conf clock.24h: "07:30", or "7:30" + a small AM/PM (clock-sn)
    void HmStr(char* b, int h, int m, const char** suf) {
        *suf = nullptr;
        if (now.h24) { char* p = put_2(b, h); *p++ = ':'; p = put_2(p, m); *p = 0; return; }
        int h12 = h % 12; if (h12 == 0) h12 = 12;
        char* p = put_i(b, h12); *p++ = ':'; p = put_2(p, m); *p = 0;
        *suf = h >= 12 ? "PM" : "AM";
    }
    int TimeW(int px, int h, int m) {
        char b[8]; const char* sf; HmStr(b, h, m, &sf);
        int w = DigitsW(px, b, true);
        if (sf) w += 6 + TW(px * 38 / 100 + 2, sf, true);
        return w;
    }
    void TimeDraw(int x, int cy, int px, int h, int m, U32 col) {
        char b[8]; const char* sf; HmStr(b, h, m, &sf);
        int w = DigitsW(px, b, true);
        Digits(x + w / 2, cy, px, b, col, true);
        if (sf) TX(x + w + 6, cy + px / 6, px * 38 / 100 + 2, sf, col, true);
    }

    void Card(int x, int y, int w, int h, int r = 14) {
        if (!P->dark) cv->SoftShadow((float)x, (float)y, (float)w, (float)h, (float)r, 6.0f, 1.0f, 26);
        cv->RoundRect(x, y, w, h, r, col_card, 255);
    }
    // kind 0 neutral, 1 accent, 2 danger, 3 green (clock-sn)
    void Button(int x, int y, int w, int h, const char* label, int act, int arg, int kind, bool on = true) {
        U32 col = col_card2, tc = col_text;
        if (kind == 1) { col = col_accent; tc = 0xFFFFFFFF; }
        else if (kind == 2) { col = P->dark ? 0xFF4A2A2C : 0xFFFBE3E1; tc = C_RED; }
        else if (kind == 3) { col = C_GREEN; tc = 0xFFFFFFFF; }
        if (!on) { col = kui::Mix(col, col_bg, 120); tc = col_text2; }
        else if (Hov(act, arg)) col = kui::Mix(col, 0xFFFFFFFF, 26);
        cv->RoundRect(x, y, w, h, h / 2, col, 255);
        TC(x + w / 2, y + h / 2, 15, label, tc, true);
        if (on) AddHit(x, y, w, h, act, arg);
    }
    void Chip(int x, int y, int w, int h, const char* label, bool sel, int act, int arg) {
        U32 col = sel ? col_accent : col_card2, tc = sel ? 0xFFFFFFFF : col_text;
        if (!sel && Hov(act, arg)) col = kui::Mix(col, col_text, 24);
        cv->RoundRect(x, y, w, h, h / 2, col, 255);
        TC(x + w / 2, y + h / 2, 14, label, tc, sel);
        AddHit(x, y, w, h, act, arg);
    }
    void Switch(int x, int cy, bool on, int act, int arg) {
        U32 track = on ? C_GREEN : (P->dark ? 0xFF4A4B55 : 0xFFD1D1D6);
        cv->RoundRect(x, cy - 14, 46, 28, 14, track, 255);
        cv->Circle(x + (on ? 32 : 14), cy, 11, 0xFFFFFFFF, 255);
        AddHit(x - 6, cy - 18, 58, 36, act, arg);
    }
    void IconBtn(int cx, int cy, int r, U32 col, int act, int arg) {
        if (Hov(act, arg)) col = kui::Mix(col, 0xFFFFFFFF, 30);
        cv->Circle(cx, cy, r, col, 255);
        AddHit(cx - r, cy - r, 2 * r, 2 * r, act, arg);
    }
    void Chevron(int cx, int cy, bool up, U32 col) {
        int d = up ? -3 : 3;
        cv->DrawLine(cx - 8, cy - d, cx, cy + d, col, 2);
        cv->DrawLine(cx, cy + d, cx + 8, cy - d, col, 2);
    }
    void Plus(int cx, int cy, int g, U32 col) {
        cv->RoundRect(cx - g, cy - 1, 2 * g + 1, 3, 1, col, 255);
        cv->RoundRect(cx - 1, cy - g, 3, 2 * g + 1, 1, col, 255);
    }
    void Cross(int cx, int cy, int g, U32 col) {
        cv->DrawLine(cx - g, cy - g, cx + g, cy + g, col, 2);
        cv->DrawLine(cx - g, cy + g, cx + g, cy - g, col, 2);
    }
    void PlayIcon(int cx, int cy, int t, U32 col) {
        for (int dy = -t; dy <= t; dy++) {
            int w = (t - iabs(dy)) * 9 / 10 + 1;
            cv->FillRect(cx - t / 2, cy + dy, w + t / 2, 1, col);
        }
    }
    void PauseIcon(int cx, int cy, int t, U32 col) {
        cv->RoundRect(cx - t + 1, cy - t, t - 1, 2 * t, 2, col, 255);
        cv->RoundRect(cx + 2, cy - t, t - 1, 2 * t, 2, col, 255);
    }
    // a one line text field; true while it has the keyboard (clock-sn)
    void TextField(int x, int y, int w, int h, const char* text, const char* hint, int fid, int act, U32 now_ms) {
        bool f = field == fid;
        cv->RoundRect(x, y, w, h, 10, col_card2, 255);
        if (f) cv->RoundOutline(x, y, w, h, 10, col_accent, 255);
        int tx = x + 12;
        if (text[0]) {
            cv->TextFit(tx, y + h / 2 - 9, kui::Face::Sans, 15.0f, text, col_text, w - 24);
        } else {
            TX(tx, y + h / 2, 15, hint, col_text2);
        }
        if (f && ((now_ms - caret_ms) / 500) % 2 == 0) {
            int cx = tx + (text[0] ? TW(15, text) : 0) + 1;
            if (cx > x + w - 10) cx = x + w - 10;
            cv->FillRect(cx, y + h / 2 - 9, 2, 18, col_accent);
        }
        AddHit(x, y, w, h, act, fid);
    }
    // the small caption over a section (clock-sn)
    void Caption(int x, int cy, const char* s) { TX(x, cy, 12, s, col_text2, true); }

    // page header: big title, one grey line, an optional round plus on the right (clock-sn)
    void Header(int& y, const char* title, const char* sub, int plus_act, bool plus_on) {
        TX(M, y + 20, 28, title, col_text, true);
        if (sub && sub[0]) TX(M, y + 50, 13, sub, col_text2);
        if (plus_act) {
            int cx = W - M - 18, cy = y + 24;
            U32 col = plus_on ? col_accent : kui::Mix(col_accent, col_bg, 150);
            if (plus_on && Hov(plus_act, 0)) col = kui::Mix(col, 0xFFFFFFFF, 30);
            cv->Circle(cx, cy, 18, col, 255);
            Plus(cx, cy, 8, 0xFFFFFFFF);
            if (plus_on) AddHit(cx - 18, cy - 18, 36, 36, plus_act, 0);
        }
        y += 68;
    }

    // tabs
    void DrawTabBar() {
        int bw = W - 2 * M;
        if (bw > 520) bw = 520;
        int x0 = (W - bw) / 2, tw = bw / 4;
        cv->RoundRect(x0, 12, tw * 4, 36, 18, col_card2, 255);
        for (int i = 0; i < 4; i++) {
            bool sel = tab == i;
            int x = x0 + i * tw;
            if (sel) cv->RoundRect(x + 2, 14, tw - 4, 32, 16, col_accent, 255);
            else if (Hov(A_TAB, i)) cv->RoundRect(x + 2, 14, tw - 4, 32, 16, col_text, 18);
            TC(x + tw / 2, 30, 14, kTabName[i], sel ? 0xFFFFFFFF : col_text, sel);
            AddHit(x, 12, tw, 36, A_TAB, i, false);
        }
    }

    // alarms
    void DrawAlarms(int y, U32 now_ms) {
        if (ed_open) { DrawAlarmEdit(y, now_ms); return; }
        char sub[48];
        int next = 0;
        int enabled = 0;
        for (int i = 0; i < n_alarms; i++) {
            if (!alarms[i].enabled) continue;
            enabled++;
            if (alarms[i].next_fire_utc > now.utc_s && (next == 0 || alarms[i].next_fire_utc < next)) next = alarms[i].next_fire_utc;
        }
        if (n_alarms == 0) scopy(sub, "No alarms yet", sizeof(sub));
        else if (!enabled || !next) scopy(sub, "All alarms are off", sizeof(sub));
        else { char t[32]; fmt_in(t, next - now.utc_s); char* p = put_s(sub, "Next alarm "); p = put_s(p, t); *p = 0; }
        Header(y, "Alarms", sub, A_ALARM_ADD, n_alarms < ClockApi::MAX_ALARMS);
        int cw = W - 2 * M;
        if (n_alarms == 0) {
            TC(W / 2, y + 70, 17, "No alarms", col_text, true);
            TC(W / 2, y + 96, 14, "Press + to add one. Alarms ring even when this app is closed.", col_text2);
            content_end = y + 130;
            return;
        }
        for (int i = 0; i < n_alarms; i++) {
            const Alarm& a = alarms[i];
            bool on = a.enabled != 0;
            int ch = 78;
            Card(M, y, cw, ch);
            if (Hov(A_ALARM_OPEN, i)) cv->RoundRect(M, y, cw, ch, 14, col_text, 10);
            AddHit(M, y, cw, ch, A_ALARM_OPEN, i);
            TimeDraw(M + 18, y + 30, 36, a.h, a.m, on ? col_text : col_text2);
            char line[96]; char dd[48];
            fmt_days(dd, sizeof(dd), a.mask);
            { char* p = line; if (a.label[0]) { p = put_s(p, a.label); p = put_s(p, ", "); } p = put_s(p, dd); *p = 0; }
            cv->TextFit(M + 18, y + 59 - 8, kui::Face::Sans, 13.0f, line, col_text2, cw - 36 - 70);
            Switch(M + cw - 18 - 46, y + ch / 2, on, A_ALARM_TOGGLE, i);
            y += ch + 12;
        }
        content_end = y;
    }

    void StartEdit(int idx) {
        ed_open = true; ed_focus = 0; ed_typed = 0; field = F_NONE; scroll = 0;
        if (idx >= 0 && idx < n_alarms) { ed = alarms[idx]; ed_new = false; }
        else {
            ed_new = true;
            ed = Alarm();
            int h = now.h + 1, m = 0;
            if (h > 23) h = 0;
            ed.h = (uint8_t)h; ed.m = (uint8_t)m; ed.enabled = 1; ed.snooze_min = 9; ed.tone = 0; ed.mask = 0;
        }
        if (!ed.snooze_min) ed.snooze_min = 9;
    }

    void TimeBox(int x, int y, int w, int h, int val, bool sel, int act, int fieldno) {
        cv->RoundRect(x, y, w, h, 16, col_card2, 255);
        if (sel) cv->RoundOutline(x, y, w, h, 16, col_accent, 255);
        char b[4]; char* p = put_2(b, val); *p = 0;
        Digits(x + w / 2, y + h / 2, 46, b, col_text, true);
        AddHit(x, y, w, h, act, fieldno);
        Chevron(x + w / 2, y - 16, true, Hov(A_ED_TIME, fieldno * 2) ? col_accent : col_text2);
        AddHit(x, y - 30, w, 28, A_ED_TIME, fieldno * 2);
        Chevron(x + w / 2, y + h + 16, false, Hov(A_ED_TIME, fieldno * 2 + 1) ? col_accent : col_text2);
        AddHit(x, y + h + 2, w, 28, A_ED_TIME, fieldno * 2 + 1);
    }

    void DrawAlarmEdit(int y, U32 now_ms) {
        int cw = W - 2 * M;
        TX(M, y + 20, 28, ed_new ? "New alarm" : "Edit alarm", col_text, true);
        Button(W - M - 84, y + 3, 84, 34, "Save", A_ED_SAVE, 0, 1);
        Button(W - M - 84 * 2 - 8, y + 3, 84, 34, "Cancel", A_ED_CANCEL, 0, 0);
        y += 46;
        // time
        int th = 124;
        Card(M, y, cw, th);
        int bw = 100, bh = 62, gap = 40;
        int bx = W / 2 - gap / 2 - bw;
        TimeBox(bx, y + 31, bw, bh, ed.h, ed_focus == 0, A_ED_FIELD, 0);
        TimeBox(bx + bw + gap, y + 31, bw, bh, ed.m, ed_focus == 1, A_ED_FIELD, 1);
        Digits(W / 2, y + 31 + bh / 2 - 2, 44, ":", col_text2, true);
        y += th + 10;
        // repeat
        Card(M, y, cw, 78);
        Caption(M + 16, y + 17, ed.mask == 0 ? "REPEAT   Once" : "REPEAT");
        {
            int inner = cw - 32, g = 6, w = (inner - 6 * g) / 7;
            for (int i = 0; i < 7; i++)
                Chip(M + 16 + i * (w + g), y + 32, w, 32, kDayChip[i], (ed.mask >> i) & 1, A_ED_DAY, i);
        }
        y += 78 + 10;
        // label
        Card(M, y, cw, 74);
        Caption(M + 16, y + 17, "LABEL");
        TextField(M + 16, y + 28, cw - 32, 36, ed.label, "Alarm", F_ALARM_LABEL, A_ED_LABEL, now_ms);
        y += 74 + 10;
        // tone and snooze
        Card(M, y, cw, 78);
        Caption(M + 16, y + 17, "SOUND");
        {
            int inner = cw - 32, g = 8, w = (inner - 2 * g) / 3;
            for (int i = 0; i < 3 && i < ClockApi::ToneCount(); i++)
                Chip(M + 16 + i * (w + g), y + 32, w, 32, kToneName[i], ed.tone == i, A_ED_TONE, i);
        }
        y += 78 + 10;
        Card(M, y, cw, 78);
        Caption(M + 16, y + 17, "SNOOZE");
        {
            int inner = cw - 32, g = 8, w = (inner - 3 * g) / 4;
            for (int i = 0; i < 4; i++) {
                char b[16]; char* p = put_i(b, kSnoozeOpts[i]); p = put_s(p, " min"); *p = 0;
                Chip(M + 16 + i * (w + g), y + 32, w, 32, b, ed.snooze_min == kSnoozeOpts[i], A_ED_SNOOZE, i);
            }
        }
        y += 78 + 4;
        if (!ed_new) {
            Button(M, y + 6, 110, 38, "Delete", A_ED_DELETE, 0, 2);
            y += 38 + 12;
        }
        content_end = y;
    }

    // timers
    void DrawTimers(int y, U32 now_ms) {
        if (tc_open) { DrawTimerCustom(y, now_ms); return; }
        char sub[40];
        int running = 0;
        for (int i = 0; i < n_timers; i++) if (timers[i].state == ClockApi::TIMER_RUNNING) running++;
        if (n_timers == 0) scopy(sub, "Nothing running", sizeof(sub));
        else { char* p = put_i(sub, running); p = put_s(p, " running, "); p = put_i(p, n_timers); p = put_s(p, " in all"); *p = 0; }
        Header(y, "Timers", sub, 0, false);
        int cw = W - 2 * M;
        // presets: one tap starts a timer
        {
            int g = 8, w = (cw - 4 * g) / 5;
            for (int i = 0; i < 4; i++) {
                char b[16]; char* p = put_i(b, kPresetMin[i]); p = put_s(p, " min"); *p = 0;
                Chip(M + i * (w + g), y, w, 38, b, false, A_TM_PRESET, kPresetMin[i]);
            }
            Chip(M + 4 * (w + g), y, w, 38, "Custom", false, A_TM_CUSTOM, 0);
        }
        y += 38 + 18;
        if (n_timers == 0) {
            TC(W / 2, y + 40, 17, "No timers", col_text, true);
            TC(W / 2, y + 66, 14, "Pick a preset or make a custom one. Timers keep counting with this app closed.", col_text2);
            content_end = y + 100;
            return;
        }
        for (int i = 0; i < n_timers; i++) {
            const TimerInfo& t = timers[i];
            int ch = 96;
            Card(M, y, cw, ch);
            bool ring = t.state == ClockApi::TIMER_RINGING, paused = t.state == ClockApi::TIMER_PAUSED;
            char nm[40];
            if (t.label[0]) scopy(nm, t.label, sizeof(nm)); else fmt_timer_name(nm, t.total_ms);
            cv->TextFit(M + 18, y + 14, kui::Face::SansBold, 15.0f, nm, col_text, cw - 18 - 130);
            int rem = TimerRemaining(t);
            char rd[16];
            if (ring) scopy(rd, "Time's up", sizeof(rd));
            else fmt_clock(rd, (rem + 999) / 1000 * 1000, false);
            U32 rc = ring ? C_RED : (paused ? col_text2 : col_text);
            if (ring) TX(M + 18, y + 58, 30, rd, rc, true);
            else Digits(M + 18 + DigitsW(38, rd, true) / 2, y + 58, 38, rd, rc, true);
            // buttons
            int bx = M + cw - 18 - 17;
            IconBtn(bx, y + 38, 17, col_card2, A_TM_DEL, i);
            Cross(bx, y + 38, 5, col_text);
            if (!ring) {
                int px2 = bx - 46;
                IconBtn(px2, y + 38, 17, paused ? C_GREEN : C_ORANGE, A_TM_PAUSE, i);
                if (paused) PlayIcon(px2 + 1, y + 38, 7, 0xFFFFFFFF); else PauseIcon(px2, y + 38, 7, 0xFFFFFFFF);
            }
            // progress
            int pw = cw - 36;
            cv->RoundRect(M + 18, y + ch - 16, pw, 5, 2, col_card2, 255);
            int fill = 0;
            if (ring) fill = pw;
            else if (t.total_ms > 0) fill = (int)((long long)pw * (t.total_ms - rem) / t.total_ms);
            if (fill < 0) fill = 0;
            if (fill > pw) fill = pw;
            if (fill >= 4) cv->RoundRect(M + 18, y + ch - 16, fill, 5, 2, ring ? C_RED : (paused ? col_text2 : col_accent), 255);
            y += ch + 12;
        }
        content_end = y;
    }

    int TcTotalMs() const { return ((tc_h * 60 + tc_m) * 60 + tc_s) * 1000; }

    void DrawTimerCustom(int y, U32 now_ms) {
        int cw = W - 2 * M;
        TX(M, y + 20, 28, "Custom timer", col_text, true);
        Button(W - M - 84, y + 3, 84, 34, "Start", A_TC_START, 0, 3, TcTotalMs() > 0);
        Button(W - M - 84 * 2 - 8, y + 3, 84, 34, "Cancel", A_TC_CANCEL, 0, 0);
        y += 46;
        int th = 138;
        Card(M, y, cw, th);
        int bw = 88, bh = 70, gap = 30;
        int total = bw * 3 + gap * 2;
        int bx = W / 2 - total / 2;
        const char* names[3] = { "hours", "min", "sec" };
        int vals[3] = { tc_h, tc_m, tc_s };
        for (int f = 0; f < 3; f++) {
            int x = bx + f * (bw + gap);
            cv->RoundRect(x, y + 34, bw, bh, 16, col_card2, 255);
            if (tc_focus == f) cv->RoundOutline(x, y + 34, bw, bh, 16, col_accent, 255);
            char b[4]; char* p = put_2(b, vals[f]); *p = 0;
            Digits(x + bw / 2, y + 34 + bh / 2 - 4, 44, b, col_text, true);
            TC(x + bw / 2, y + 34 + bh - 12, 11, names[f], col_text2);
            AddHit(x, y + 34, bw, bh, A_TC_STEP, 100 + f);
            Chevron(x + bw / 2, y + 18, true, Hov(A_TC_STEP, f * 2) ? col_accent : col_text2);
            AddHit(x, y + 4, bw, 28, A_TC_STEP, f * 2);
            Chevron(x + bw / 2, y + 34 + bh + 16, false, Hov(A_TC_STEP, f * 2 + 1) ? col_accent : col_text2);
            AddHit(x, y + 34 + bh + 2, bw, 28, A_TC_STEP, f * 2 + 1);
            if (f < 2) Digits(x + bw + gap / 2, y + 34 + bh / 2 - 4, 40, ":", col_text2, true);
        }
        y += th + 10;
        Card(M, y, cw, 74);
        Caption(M + 16, y + 17, "NAME");
        TextField(M + 16, y + 28, cw - 32, 36, tlabel, "Timer", F_TIMER_LABEL, A_TC_LABEL, now_ms);
        y += 74 + 10;
        Card(M, y, cw, 78);
        Caption(M + 16, y + 17, "SOUND");
        {
            int inner = cw - 32, g = 8, w = (inner - 2 * g) / 3;
            for (int i = 0; i < 3 && i < ClockApi::ToneCount(); i++)
                Chip(M + 16 + i * (w + g), y + 32, w, 32, kToneName[i], tc_tone == i, A_TC_TONE, i);
        }
        y += 78 + 4;
        content_end = y;
    }

    // stopwatch
    void DrawStopwatch(int y, U32 now_ms) {
        (void)now_ms;
        int el = SwElapsed();
        char tb[24];
        fmt_clock(tb, el, true);
        int px = W / 9;
        if (px > 76) px = 76;
        if (px < 36) px = 36;
        Digits(W / 2, y + 62, px, tb, col_text, false);
        // two round buttons
        int r = 36, cy = y + 150;
        int lx = W / 2 - 96, rx = W / 2 + 96;
        bool can_lap = sw_run && n_laps < 99, can_reset = !sw_run && el > 0;
        {
            U32 col = (can_lap || can_reset) ? col_card2 : kui::Mix(col_card2, col_bg, 140);
            if ((can_lap || can_reset) && Hov(A_SW_SIDE, 0)) col = kui::Mix(col, col_text, 24);
            cv->Circle(lx, cy, r, col, 255);
            TC(lx, cy, 15, sw_run ? "Lap" : "Reset", (can_lap || can_reset) ? col_text : col_text2, true);
            if (can_lap || can_reset) AddHit(lx - r, cy - r, 2 * r, 2 * r, A_SW_SIDE, 0);
        }
        {
            U32 col = sw_run ? C_RED : C_GREEN;
            if (Hov(A_SW_MAIN, 0)) col = kui::Mix(col, 0xFFFFFFFF, 30);
            cv->Circle(rx, cy, r, col, 255);
            TC(rx, cy, 15, sw_run ? "Stop" : (el > 0 ? "Resume" : "Start"), 0xFFFFFFFF, true);
            AddHit(rx - r, cy - r, 2 * r, 2 * r, A_SW_MAIN, 0);
        }
        y = cy + r + 26;
        int cw = W - 2 * M;
        if (n_laps == 0) { content_end = y; return; }
        // best and worst lap, only when there is something to compare (clock-sn)
        int best = -1, worst = -1;
        if (n_laps >= 3) {
            int bt = 0x7FFFFFFF, wt = -1;
            for (int i = 0; i < n_laps; i++) {
                int lt = laps[i] - (i ? laps[i - 1] : 0);
                if (lt < bt) { bt = lt; best = i; }
                if (lt > wt) { wt = lt; worst = i; }
            }
        }
        int rh = 42;
        cv->FillRect(M, y, cw, 1, kui::Mix(col_bg, col_text, 40));
        for (int k = n_laps - 1; k >= 0; k--) {
            int lt = laps[k] - (k ? laps[k - 1] : 0);
            U32 tc = k == best ? C_GREEN : (k == worst ? C_RED : col_text);
            char nm[16]; char* p = put_s(nm, "Lap "); p = put_i(p, k + 1); *p = 0;
            TX(M + 6, y + rh / 2, 16, nm, tc);
            char t1[20], t2[20];
            fmt_clock(t1, lt, true); fmt_clock(t2, laps[k], true);
            TR(M + cw - 6, y + rh / 2, 16, t2, col_text2);
            TR(M + cw * 6 / 10, y + rh / 2, 16, t1, tc);
            y += rh;
            cv->FillRect(M, y, cw, 1, kui::Mix(col_bg, col_text, 40));
        }
        content_end = y + 6;
    }

    // world clock
    void DrawAnalog(int cx, int cy, int r) {
        cv->Circle(cx, cy, r, col_card2, 255);
        for (int i = 0; i < 12; i++) {
            int idx = i * 5;
            int x0 = cx + (r - 6) * SIN60[idx] / 1000, y0 = cy - (r - 6) * SIN60[(idx + 15) % 60] / 1000;
            int x1 = cx + (r - 2) * SIN60[idx] / 1000, y1 = cy - (r - 2) * SIN60[(idx + 15) % 60] / 1000;
            cv->DrawLine(x0, y0, x1, y1, col_text2, i % 3 == 0 ? 2 : 1);
        }
        int hi = ((now.h % 12) * 5 + now.m / 12) % 60;
        cv->DrawLine(cx, cy, cx + (r * 5 / 10) * SIN60[hi] / 1000, cy - (r * 5 / 10) * SIN60[(hi + 15) % 60] / 1000, col_text, 3);
        cv->DrawLine(cx, cy, cx + (r * 78 / 100) * SIN60[now.m % 60] / 1000, cy - (r * 78 / 100) * SIN60[(now.m + 15) % 60] / 1000, col_text, 2);
        cv->DrawLine(cx, cy, cx + (r * 82 / 100) * SIN60[now.s % 60] / 1000, cy - (r * 82 / 100) * SIN60[(now.s + 15) % 60] / 1000, C_ORANGE, 1);
        cv->Circle(cx, cy, 3, C_ORANGE, 255);
    }

    void DrawWorld(int y, U32 now_ms) {
        if (pick_open) { DrawPicker(y, now_ms); return; }
        char sub[40];
        { char* p = put_i(sub, n_cities); p = put_s(p, n_cities == 1 ? " city" : " cities"); *p = 0; }
        Header(y, "World Clock", sub, A_W_ADD, n_cities < ClockApi::MAX_CITIES);
        int cw = W - 2 * M;
        // local time card with the analog face
        {
            int ch = 100;
            Card(M, y, cw, ch);
            DrawAnalog(M + 18 + 38, y + ch / 2, 38);
            int tx = M + 18 + 76 + 18;
            TX(tx, y + 24, 13, "Local time", col_text2, true);
            TimeDraw(tx, y + 56, 40, now.h, now.m, col_text);
            char ub[40]; fmt_utc(ub, now.offset_s / 60);
            if (now.dst) { char* q = put_s(ub + slen(ub), ", summer time"); *q = 0; }
            TX(tx, y + 82, 12, ub, col_text2);
            y += ch + 14;
        }
        if (n_cities == 0) {
            TC(W / 2, y + 36, 17, "No cities", col_text, true);
            TC(W / 2, y + 62, 14, "Press + to add a city from the list.", col_text2);
            content_end = y + 90;
            return;
        }
        int local_min = now.offset_s / 60;
        long long local_day = FloorDiv(now.local_s, 86400);
        for (int i = 0; i < n_cities; i++) {
            const WorldCity& c = cities[i];
            int off = c.offset_min + (c.dst ? 60 : 0);
            long long cs = (long long)now.utc_s + (long long)off * 60;
            long long day = FloorDiv(cs, 86400);
            int rem = (int)(cs - day * 86400);
            int ch = 78;
            Card(M, y, cw, ch);
            cv->TextFit(M + 18, y + 15, kui::Face::SansBold, 17.0f, c.name, col_text, cw - 18 - 210);
            char d[48];
            const char* dn = day == local_day ? "Today" : (day > local_day ? "Tomorrow" : "Yesterday");
            char df[24]; fmt_diff(df, off - local_min);
            { char* p = put_s(d, dn); p = put_s(p, ", "); p = put_s(p, df); *p = 0; }
            int dw_ = TX(M + 18, y + 54, 13, d, col_text2);
            // a quiet Remove link after the day line
            {
                int lx = M + 18 + dw_ + 16, lw = TW(13, "Remove", true);
                bool hv = Hov(A_W_DEL, i);
                TX(lx, y + 54, 13, "Remove", hv ? C_RED : col_text2, true);
                AddHit(lx - 6, y + 42, lw + 12, 24, A_W_DEL, i);
            }
            TimeDraw(M + cw - 18 - TimeW(32, rem / 3600, (rem % 3600) / 60), y + 26, 32, rem / 3600, (rem % 3600) / 60, col_text);
            // the summer time box, under the time
            TR(M + cw - 18 - 46 - 10, y + 56, 12, "Summer time", col_text2);
            Switch(M + cw - 18 - 46, y + 56, c.dst != 0, A_W_DST, i);
            y += ch + 12;
        }
        content_end = y;
    }

    static long long FloorDiv(long long a, long long b) {
        long long q = a / b;
        if ((a % b != 0) && ((a < 0) != (b < 0))) q--;
        return q;
    }

    void DrawPicker(int y, U32 now_ms) {
        int cw = W - 2 * M;
        TX(M, y + 20, 28, "Add a city", col_text, true);
        Button(W - M - 92, y + 4, 92, 34, "Cancel", A_W_CANCEL, 0, 0);
        y += 54;
        TextField(M, y, cw, 40, search, "Search cities", F_SEARCH, A_W_SEARCH, now_ms);
        y += 40 + 12;
        int shown = 0;
        int cnt = ClockApi::WorldCatalogCount();
        for (int i = 0; i < cnt; i++) {
            const char* nm = ClockApi::WorldCatalogName(i);
            if (!contains_ci(nm, search)) continue;
            bool added = false;
            for (int k = 0; k < n_cities; k++) if (strcmp_eq(cities[k].name, nm)) added = true;
            int rh = 48;
            Card(M, y, cw, rh, 12);
            if (!added && Hov(A_W_PICK, i)) cv->RoundRect(M, y, cw, rh, 12, col_text, 10);
            TX(M + 18, y + rh / 2, 16, nm, added ? col_text2 : col_text, !added);
            if (added) TR(M + cw - 18, y + rh / 2, 13, "Added", col_text2);
            else {
                char ub[16]; fmt_utc(ub, ClockApi::WorldCatalogOffset(i));
                TR(M + cw - 18, y + rh / 2, 13, ub, col_text2);
                AddHit(M, y, cw, rh, A_W_PICK, i);
            }
            y += rh + 6;
            shown++;
        }
        if (!shown) TC(W / 2, y + 30, 15, "No city matches", col_text2);
        content_end = y + 10;
    }

    static bool strcmp_eq(const char* a, const char* b) {
        int i = 0;
        while (a[i] && a[i] == b[i]) i++;
        return a[i] == b[i];
    }

    int content_end = 0;

    // AppHandler
    void OnCreate(kui::Window& w) override {
        kui::DrawDiff(w, true);
        tick_id = kui::StartTimer(&w, 250, true);
        for (int i = 0; i < ClockApi::MAX_TIMERS; i++) tdisp[i].id = 0;
        Refresh();
        kui::Log("clock", "open");
    }

    bool OnClose(kui::Window& w) override {
        (void)w;
        if (tick_id) kui::StopTimer(tick_id);
        return true;
    }

    void SetTab(int t) {
        if (t == tab) return;
        tab = t; scroll = 0; field = F_NONE;
    }

    void ResetView() { scroll = 0; field = F_NONE; }

    void Act(kui::Window& w, int act, int arg) {
        (void)w;
        switch (act) {
        case A_TAB: SetTab(arg); break;
        // alarms
        case A_ALARM_ADD: StartEdit(-1); break;
        case A_ALARM_OPEN: StartEdit(arg); break;
        case A_ALARM_TOGGLE:
            if (arg >= 0 && arg < n_alarms) { ClockApi::AlarmEnable(alarms[arg].id, !alarms[arg].enabled); Refresh(); }
            break;
        case A_ED_TIME: {
            int f = arg / 2, up = (arg % 2) == 0;
            AdjustTime(f, up ? 1 : -1);
            break;
        }
        case A_ED_FIELD: ed_focus = arg; ed_typed = 0; field = F_NONE; break;
        case A_ED_DAY: ed.mask ^= (uint8_t)(1 << arg); break;
        case A_ED_TONE: ed.tone = (uint8_t)arg; break;
        case A_ED_SNOOZE: ed.snooze_min = (uint8_t)kSnoozeOpts[arg & 3]; break;
        case A_ED_LABEL: field = F_ALARM_LABEL; caret_ms = kui::NowMs(); break;
        case A_ED_SAVE: SaveAlarm(); break;
        case A_ED_CANCEL: ed_open = false; ResetView(); break;
        case A_ED_DELETE:
            if (!ed_new) ClockApi::AlarmRemove(ed.id);
            ed_open = false; ResetView(); Refresh();
            break;
        // timers
        case A_TM_PRESET: {
            char nm[32]; fmt_timer_name(nm, arg * 60000);
            ClockApi::TimerAdd(nm, arg * 60000, 0);
            Refresh();
            break;
        }
        case A_TM_CUSTOM: tc_open = true; field = F_NONE; scroll = 0; tc_focus = 1; break;
        case A_TM_PAUSE:
            if (arg >= 0 && arg < n_timers) {
                if (timers[arg].state == ClockApi::TIMER_PAUSED) ClockApi::TimerResume(timers[arg].id);
                else ClockApi::TimerPause(timers[arg].id);
                Refresh();
            }
            break;
        case A_TM_DEL:
            if (arg >= 0 && arg < n_timers) {
                if (timers[arg].state == ClockApi::TIMER_RINGING) ClockApi::Dismiss();
                ClockApi::TimerRemove(timers[arg].id);
                Refresh();
            }
            break;
        case A_TC_STEP:
            if (arg >= 100) { tc_focus = arg - 100; field = F_NONE; }
            else StepTimer(arg / 2, (arg % 2) == 0 ? 1 : -1);
            break;
        case A_TC_TONE: tc_tone = arg; break;
        case A_TC_LABEL: field = F_TIMER_LABEL; caret_ms = kui::NowMs(); break;
        case A_TC_START: StartCustomTimer(); break;
        case A_TC_CANCEL: tc_open = false; ResetView(); break;
        // stopwatch
        case A_SW_MAIN:
            if (sw_run) { sw_acc += (int)(kui::NowMs() - sw_t0); sw_run = false; }
            else { sw_t0 = kui::NowMs(); sw_run = true; w.RequestAnimationFrame(); }
            break;
        case A_SW_SIDE:
            if (sw_run) { if (n_laps < 99) laps[n_laps++] = SwElapsed(); }
            else { sw_acc = 0; n_laps = 0; scroll = 0; }
            break;
        // world clock
        case A_W_ADD: pick_open = true; search[0] = 0; field = F_SEARCH; caret_ms = kui::NowMs(); scroll = 0; break;
        case A_W_CANCEL: pick_open = false; ResetView(); break;
        case A_W_SEARCH: field = F_SEARCH; caret_ms = kui::NowMs(); break;
        case A_W_PICK: {
            const char* nm = ClockApi::WorldCatalogName(arg);
            ClockApi::WorldAdd(nm, ClockApi::WorldCatalogOffset(arg), false);
            pick_open = false; ResetView(); Refresh();
            break;
        }
        case A_W_DEL: ClockApi::WorldRemove(arg); Refresh(); break;
        case A_W_DST:
            if (arg >= 0 && arg < n_cities) { ClockApi::WorldSetDst(arg, !cities[arg].dst); Refresh(); }
            break;
        default: break;
        }
    }

    void AdjustTime(int f, int d) {
        if (f == 0) ed.h = (uint8_t)((ed.h + 24 + d) % 24);
        else ed.m = (uint8_t)((ed.m + 60 + d) % 60);
        ed_typed = 0;
    }
    void StepTimer(int f, int d) {
        if (f == 0) { tc_h += d; if (tc_h < 0) tc_h = 23; if (tc_h > 23) tc_h = 0; }
        else if (f == 1) { tc_m += d; if (tc_m < 0) tc_m = 59; if (tc_m > 59) tc_m = 0; }
        else { tc_s += d; if (tc_s < 0) tc_s = 59; if (tc_s > 59) tc_s = 0; }
    }

    void SaveAlarm() {
        ed.enabled = 1;
        ed.once_utc_s = 0;
        if (!ed.snooze_min) ed.snooze_min = 9;
        if (ed_new) ClockApi::AlarmAdd(&ed); else ClockApi::AlarmUpdate(&ed);
        ed_open = false; ResetView(); Refresh();
    }

    void StartCustomTimer() {
        int ms = TcTotalMs();
        if (ms <= 0) return;
        char nm[40];
        if (tlabel[0]) scopy(nm, tlabel, sizeof(nm)); else fmt_timer_name(nm, ms);
        ClockApi::TimerAdd(nm, ms, tc_tone);
        tc_open = false; tlabel[0] = 0; ResetView(); Refresh();
    }

    char* FieldBuf(int* cap) {
        *cap = 32;
        if (field == F_ALARM_LABEL) return ed.label;
        if (field == F_SEARCH) return search;
        if (field == F_TIMER_LABEL) return tlabel;
        return nullptr;
    }

    bool TextKey(const kui::Event& e) {
        int cap;
        char* b = FieldBuf(&cap);
        if (!b) return false;
        int len = slen(b);
        caret_ms = kui::NowMs();
        if (e.key == kui::K_BS || e.key == kui::K_DEL_ASCII) {
            // drop the last utf-8 character
            if (len > 0) { len--; while (len > 0 && ((unsigned char)b[len] & 0xC0) == 0x80) len--; b[len] = 0; }
            return true;
        }
        if (e.key == kui::K_ENTER || e.key == '\r') {
            if (field == F_SEARCH) { field = F_NONE; return true; }
            field = F_NONE;
            return true;
        }
        if (e.key == kui::K_ESC) { field = F_NONE; return true; }
        if (e.mods & (kui::M_CTRL | kui::M_ALT | kui::M_SUPER)) return false;
        if (e.key >= 0x90 && e.key < 0xC0) return true;       // arrows and the like: swallow
        if (e.text[0]) {
            int n = slen(e.text);
            if (len + n < cap) { for (int i = 0; i < n; i++) b[len + i] = e.text[i]; b[len + n] = 0; }
            return true;
        }
        if (e.key >= 32 && e.key < 127 && len + 1 < cap) { b[len] = (char)e.key; b[len + 1] = 0; }
        return true;
    }

    bool OnEvent(kui::Window& w, const kui::Event& e) override {
        switch (e.type) {
        case kui::EventType::Timer: {
            if (e.timer_id != tick_id) return false;
            Refresh();
            if (sw_run) w.RequestAnimationFrame();
            // redraw only when something on screen can have changed: the minute on the alarms
            // tab, the second on the others, and any change in the lists (clock-sn)
            U32 sig = (U32)(tab == T_ALARMS ? now.utc_s / 60 : (tab == T_STOPWATCH ? 0 : now.utc_s)) * 2654435761u;
            sig += (U32)(n_alarms * 131 + n_timers * 17 + n_cities * 7);
            for (int i = 0; i < n_alarms; i++) sig = sig * 31u + (U32)(alarms[i].enabled + alarms[i].h * 3 + alarms[i].m * 5 + alarms[i].mask * 7);
            for (int i = 0; i < n_cities; i++) sig = sig * 31u + (U32)(cities[i].dst + 1);
            for (int i = 0; i < n_timers; i++) sig = sig * 31u + (U32)(timers[i].state * 1000 + (TimerRemaining(timers[i]) + 999) / 1000);
            if (sig == last_sig) return false;
            last_sig = sig;
            return true;
        }
        case kui::EventType::PointerMove: {
            mx = e.x; my = e.y;
            int i = HitAt(e.x, e.y);
            int a = i >= 0 ? hits[i].act : 0, g = i >= 0 ? hits[i].arg : 0;
            if (a == hov_act && g == hov_arg) return false;
            hov_act = a; hov_arg = g;
            return true;
        }
        case kui::EventType::PointerLeave:
            if (!hov_act) return false;
            hov_act = 0; hov_arg = 0; mx = my = -1;
            return true;
        case kui::EventType::Click: {
            int i = HitAt(e.x, e.y);
            if (i < 0) { if (field) { field = F_NONE; return true; } return false; }
            int a = hits[i].act, g = hits[i].arg;
            if (field && a != A_ED_LABEL && a != A_TC_LABEL && a != A_W_SEARCH) field = F_NONE;
            Act(w, a, g);
            return true;
        }
        case kui::EventType::Scroll: {
            int st = e.scroll_steps;
            scroll -= st * 48;
            if (scroll < 0) scroll = 0;
            if (scroll > max_scroll) scroll = max_scroll;
            return true;
        }
        case kui::EventType::Resize:
            return true;
        case kui::EventType::ThemeChanged:
            w.SetBackground(BgColour());
            return true;
        case kui::EventType::KeyDown:
            return Key(w, e);
        default:
            return false;
        }
    }

    bool Key(kui::Window& w, const kui::Event& e) {
        int k = e.key;
        if (k == kui::K_SHIFT || k == kui::K_CTRL || k == kui::K_ALT || k == kui::K_SUPER) return false;
        if (field) return TextKey(e);
        // Ctrl+1..4 / Ctrl+Tab move between the tabs
        if ((e.mods & kui::M_CTRL) && k >= '1' && k <= '4') { SetTab(k - '1'); return true; }
        if (k == kui::K_TAB || k == kui::K_BTAB) {
            if (e.mods & kui::M_CTRL) { SetTab((tab + ((e.mods & kui::M_SHIFT) ? 3 : 1)) % 4); return true; }
        }
        if (tab == T_ALARMS && ed_open) {
            if (k == kui::K_ESC) { ed_open = false; ResetView(); return true; }
            if (k == kui::K_ENTER || k == '\r') { SaveAlarm(); return true; }
            if (k == kui::K_UP) { AdjustTime(ed_focus, 1); return true; }
            if (k == kui::K_DOWN) { AdjustTime(ed_focus, -1); return true; }
            if (k == kui::K_LEFT) { ed_focus = 0; ed_typed = 0; return true; }
            if (k == kui::K_RIGHT || k == ':') { ed_focus = 1; ed_typed = 0; return true; }
            if (k >= '0' && k <= '9') {
                int d = k - '0';
                int cur = ed_focus == 0 ? ed.h : ed.m;
                int lim = ed_focus == 0 ? 23 : 59;
                int nv = ed_typed == 1 ? cur * 10 + d : d;
                if (nv > lim) nv = d;
                if (ed_focus == 0) ed.h = (uint8_t)nv; else ed.m = (uint8_t)nv;
                ed_typed++;
                if (ed_typed >= 2 || nv * 10 > lim) { ed_typed = 0; if (ed_focus == 0) ed_focus = 1; }
                return true;
            }
            return false;
        }
        if (tab == T_TIMERS && tc_open) {
            if (k == kui::K_ESC) { tc_open = false; ResetView(); return true; }
            if (k == kui::K_ENTER || k == '\r') { StartCustomTimer(); return true; }
            if (k == kui::K_UP) { StepTimer(tc_focus, 1); return true; }
            if (k == kui::K_DOWN) { StepTimer(tc_focus, -1); return true; }
            if (k == kui::K_LEFT) { if (tc_focus > 0) tc_focus--; return true; }
            if (k == kui::K_RIGHT) { if (tc_focus < 2) tc_focus++; return true; }
            return false;
        }
        if (tab == T_WORLD && pick_open) {
            if (k == kui::K_ESC) { pick_open = false; ResetView(); return true; }
            if (k >= 32 && k < 127) { field = F_SEARCH; return TextKey(e); }
            return false;
        }
        if (tab == T_STOPWATCH) {
            if (k == ' ' || k == kui::K_ENTER || k == 's' || k == 'S') { Act(w, A_SW_MAIN, 0); return true; }
            if (k == 'l' || k == 'L') { if (sw_run) Act(w, A_SW_SIDE, 0); return true; }
            if (k == 'r' || k == 'R') { if (!sw_run) Act(w, A_SW_SIDE, 0); return true; }
        }
        if (k == kui::K_UP || k == kui::K_PGUP) { scroll -= (k == kui::K_UP ? 48 : 240); if (scroll < 0) scroll = 0; return true; }
        if (k == kui::K_DOWN || k == kui::K_PGDN) { scroll += (k == kui::K_DOWN ? 48 : 240); if (scroll > max_scroll) scroll = max_scroll; return true; }
        if (k == kui::K_LEFT) { SetTab((tab + 3) % 4); return true; }
        if (k == kui::K_RIGHT) { SetTab((tab + 1) % 4); return true; }
        if (k == 'n' || k == 'N' || k == '+') {
            if (tab == T_ALARMS) { Act(w, A_ALARM_ADD, 0); return true; }
            if (tab == T_WORLD) { Act(w, A_W_ADD, 0); return true; }
            if (tab == T_TIMERS) { Act(w, A_TM_CUSTOM, 0); return true; }
        }
        return false;
    }

    U32 BgColour() const {
        return kui::CurrentTheme().pal.dark ? 0xFF1C1C21 : 0xFFF5F5F7;
    }

    void OnFrame(kui::Window& win, kui::Canvas& c, U32 now_ms) override {
        cv = &c;
        P = &kui::CurrentTheme().pal;
        W = c.Width(); H = c.Height();
        M = W >= 640 ? (W - 600) / 2 : 20;
        if (M < 16) M = 16;
        bool dark = P->dark;
        col_bg = dark ? 0xFF1C1C21 : 0xFFF5F5F7;
        col_card = dark ? 0xFF2A2B33 : 0xFFFFFFFF;
        col_card2 = dark ? 0xFF3A3B44 : 0xFFE6E6EB;
        col_text = P->text; col_text2 = P->text2; col_accent = P->accent;
        if (const kui::Theme& t = kui::CurrentTheme(); kui::Themed(t)) { col_bg = t.app.win; col_card = t.app.card; col_card2 = t.app.hover; }
        n_hit = 0;
        c.FillRect(0, 0, W, H, col_bg);
        if (now_ms - refresh_ms > 120u) { refresh_ms = now_ms; Refresh(); }
        body_y = 60;
        DrawTabBar();
        // body, scrolled under the tab bar
        if (scroll > max_scroll) scroll = max_scroll;
        c.PushClip(0, body_y, W, H - body_y);
        int y0 = body_y + 8 - scroll;
        content_end = y0;
        switch (tab) {
        case T_ALARMS: DrawAlarms(y0, now_ms); break;
        case T_TIMERS: DrawTimers(y0, now_ms); break;
        case T_STOPWATCH: DrawStopwatch(y0, now_ms); break;
        default: DrawWorld(y0, now_ms); break;
        }
        c.PopClip();
        int total = content_end + scroll - body_y + 8;
        max_scroll = total > H - body_y ? total - (H - body_y) : 0;
        if (scroll > max_scroll) scroll = max_scroll;
        // a hint scrollbar when the page is taller than the window
        if (max_scroll > 0) {
            int th = H - body_y;
            int bh = th * th / (th + max_scroll);
            if (bh < 24) bh = 24;
            int by = body_y + (th - bh) * scroll / max_scroll;
            c.RoundRect(W - 7, by, 4, bh, 2, col_text, 60);
        }
        if (sw_run) win.RequestAnimationFrame();
        else if (field) win.RequestFrameAt(now_ms + 500);
    }
};

kui::AppHandler* clock_make() { return new ClockApp; }

kui::WindowSpec clock_spec() {
    kui::WindowSpec s;
    s.title = "Clock";
    s.app_id = "clock";
    s.w = 600; s.h = 600;
    s.min_w = 420; s.min_h = 400;
    s.x = -1; s.y = -1;
    s.resizable = true;
    s.closable = true;
    s.bg = kui::CurrentTheme().pal.dark ? 0xFF1C1C21 : 0xFFF5F5F7;
    s.app_icon = -1;
    return s;
}

}  // namespace

KUI_APP(clock, clock_spec(), clock_make)

