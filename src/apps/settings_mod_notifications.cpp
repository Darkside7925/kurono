//  kurono os - settings module: notifications
//  Do Not Disturb (the switch, quiet hours, "let errors through") and the
//  notification history, newest first. This file is built twice: into the
//  kernel and into the ring-3 Settings app. Both reach NotificationManager
//  (src/ui/notification.h); the ring-3 side answers it over the settings
//  service (src/kui/ring3/kui_r3_settings.cpp). Times are shown in the zone
//  the clock follows, through ClockUI and TzDb, which both builds have.
#include "system_settings.h"
#include "../system/ui_config.h"
#include "settings_kit.h"
#include "clock_ui.h"
#include "../ui/notification.h"
#include "../kernel/tz.h"
#include "../drivers/graphics.h"
#include "../drivers/timer.h"

using namespace SettingsUI;

namespace {

const int HIST_ROW_H = 58;
const int SLIDER_MAX = 1425;     // 23:45, the last 15 minute step

bool    s_dnd = false;           // the Do Not Disturb switch
bool    s_quiet = false;         // quiet hours on
int     s_from = 1320;           // minutes after local midnight
int     s_to = 420;
bool    s_errors = true;         // let errors through
int     s_unseen_open = 0;       // history rows that were unseen when the page opened
bool    s_osd = true;            // osd.enabled
int     s_osdpos = 0;            // osd.position: 0 bottom, 1 top

// nearest 15 minute step, inside the slider range.
int round15(int m){
    if(m < 0) m = 0;
    m = ((m + 7) / 15) * 15;
    if(m > SLIDER_MAX) m = SLIDER_MAX;
    return m;
}

// seconds east of UTC for a unix time: the real zone when one is set, else the
// manual offset the clock page keeps.
int32_t offset_at(uint32_t utc){
    (void)ClockUI::Count();     // loads the zone table in ring 3 (the kernel has it already)
    const char* z = ClockUI::Zone();
    if(z && z[0]){
        int idx = TzDb::FindZone(z);
        TzResult r;
        if(idx >= 0 && TzDb::LocalFromUtc(idx, (int64_t)utc, &r)) return r.offset;
    }
    return ClockUI::ManualMinutes() * 60 + (ClockUI::ManualDst() ? 3600 : 0);
}

// the local time of a history record, as the clock writes it
void time_text(uint32_t utc, char* o){
    int64_t local = (int64_t)utc + (int64_t)offset_at(utc);
    ClockText((int)((((local % 86400) + 86400) % 86400) / 60), o, 16);
}

void apply_schedule(){
    NotificationManager::Schedule sc;
    sc.enabled = s_quiet;
    sc.from_min = s_from;
    sc.to_min = s_to;
    sc.allow_errors = s_errors;
    NotificationManager::SetSchedule(sc);
}

void notif_on_show(){
    s_dnd = NotificationManager::DoNotDisturbManual();
    NotificationManager::Schedule sc;
    NotificationManager::GetSchedule(&sc);
    s_quiet = sc.enabled;
    s_osd = UIConfig::Int("osd.enabled", 1) != 0;
    { const char* p = UIConfig::Str("osd.position", "bottom"); s_osdpos = p && (p[0] == 't' || p[0] == 'T') ? 1 : 0; }
    s_from = round15(sc.from_min);
    s_to = round15(sc.to_min);
    s_errors = sc.allow_errors;
    // the rows that were unseen are the newest ones; remember them, then mark all seen.
    s_unseen_open = NotificationManager::UnseenCount();
    NotificationManager::MarkAllSeen();
}

void history_row(int i){
    NotificationManager::Record rec;
    if(!NotificationManager::HistoryGet(i, &rec)) return;
    Rect r = Custom(HIST_ROW_H, true);
    if(r.w == 0) return;
    if(!Drawing()) return;
    const SettingsUI::Theme& t = T();
    const bool unseen = i < s_unseen_open;
    char tm[16];
    if(rec.time) time_text(rec.time, tm); else tm[0] = 0;
    char who[56];
    StrCpy(who, rec.app, sizeof(who));
    if(rec.held) StrApp(who, ", held back", sizeof(who));
    if(unseen) Disc((float)r.x - 9.0f, (float)r.y + 18.0f, 3.5f, t.accent);
    const int tw = tm[0] ? TextWidth(12.5f, tm) : 0, ww = TextWidth(12.5f, who);
    SKit::TextFit(r.x, r.y + 9, 14.0f, rec.title, t.text, r.w - tw - 16, true);
    if(tw) Text(r.x + r.w - tw, r.y + 11, 12.5f, tm, t.text2);
    SKit::TextFit(r.x, r.y + 31, 13.0f, rec.body, t.text2, r.w - ww - 16);
    Text(r.x + r.w - ww, r.y + 32, 12.5f, who, t.text2);
}

void notif_build(){
    // the info snapshot (ring 3) refreshes only on frames, and an idle window draws none:
    // ask for the next frame here, so the page keeps up with new posts while it is open.
    Graphics::RequestFrameAt(Timer::GetRealMs() + 1000);
    Group("Do not disturb", "Notifications wait in the list below.");
    // the switch may have changed outside this page (the Focus tile, the menu bar):
    // read the live value before the toggle, so the label and the switch agree.
    s_dnd = NotificationManager::DoNotDisturbManual();
    if(Toggle("Now", &s_dnd, !s_dnd && NotificationManager::DoNotDisturb() ? "On because of the hours below" : nullptr)) NotificationManager::SetDoNotDisturb(s_dnd);
    if(Toggle("Every day", &s_quiet)) apply_schedule();
    if(s_quiet && DayRange("Between", &s_from, &s_to, true) && Committed()) apply_schedule();
    if(Toggle("Problems come through anyway", &s_errors)) apply_schedule();
    EndGroup();

    Group("On the screen", "The small sign for volume, brightness and lock keys.");
    if(Toggle("Show it", &s_osd)){ UIConfig::SetInt("osd.enabled", s_osd ? 1 : 0, true); UIConfig::Save(); }
    if(s_osd){
        static const char* const pos[2] = { "Bottom", "Top" };
        if(Segmented("Where", pos, 2, &s_osdpos)){ UIConfig::Set("osd.position", s_osdpos ? "top" : "bottom", true); UIConfig::Save(); }
    }
    EndGroup();

    int count = NotificationManager::HistoryCount();
    Group("Earlier", "New ones since your last visit are marked.");
    if(count == 0) Info("", "Nothing yet");
    for(int i = 0; i < count; i++) history_row(i);
    if(count > 0){
        static const char* const t[1] = { "Clear the list" }; static const int k[1] = { BTN_DESTRUCTIVE };
        if(Buttons(t, k, 1) == 0){ NotificationManager::HistoryClear(); s_unseen_open = 0; }
    }
    EndGroup();
}

}  // namespace

extern const SettingsModule g_notifications_module = {
    "notifications", "Notifications", "", notif_on_show, nullptr, nullptr, nullptr, notif_build
};
// end
