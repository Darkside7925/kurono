//  kurono os - settings module: language & time
//  the time as it will be written, the internet clock, the time zone and the formats of the region. the keyboard layout
//  is on the keyboard page.
#include "system_settings.h"
#include "settings_kit.h"
#include "../system/ui_config.h"
#include "../net/sntp.h"
#include "clock_ui.h"
#include "../drivers/graphics.h"
#include "../drivers/timer.h"

using namespace SettingsUI;

namespace {

struct Region { const char* id; const char* name; bool h24; int datefmt; int weekstart; };
// datefmt: 0 day first, 1 month first, 2 year first. weekstart: 0 monday, 1 sunday.
const Region kRegions[] = {
    { "us", "United States",  false, 1, 1 },
    { "gb", "United Kingdom", true,  0, 0 },
    { "de", "Germany",        true,  0, 0 },
    { "fr", "France",         true,  0, 0 },
    { "es", "Spain",          true,  0, 0 },
    { "it", "Italy",          true,  0, 0 },
    { "jp", "Japan",          true,  2, 1 },
    { "ca", "Canada",         false, 2, 1 },
    { "au", "Australia",      false, 0, 0 },
};
const int kRegionCount = (int)(sizeof(kRegions) / sizeof(kRegions[0]));

bool same(const char* a, const char* b){
    while(*a && *a == *b){ a++; b++; }
    return *a == *b;
}

int  s_region = 0, s_datefmt = 1, s_week = 1;
bool s_h24 = false, s_ntp = true;

void load(){
    const char* r = UIConfig::Str("locale.region", "us");
    s_region = 0;
    for(int i = 0; i < kRegionCount; i++) if(same(kRegions[i].id, r)) s_region = i;
    s_h24 = UIConfig::Bool("clock.24h", kRegions[s_region].h24);
    s_datefmt = UIConfig::Int("locale.datefmt", kRegions[s_region].datefmt);
    s_week = UIConfig::Int("locale.weekstart", kRegions[s_region].weekstart);
}

// the time zone picker. it holds every zone, the search field filters it, and the
// page shows the first 8 matches.
namespace TzPick {
    static bool s_open = false;
    static char s_query[32] = {0};
    static const int kRows = 8;
    static int s_hits[kRows];
    static int s_sel = 0;
    static bool s_manual = false;
    static int  s_minutes = 0;
    static bool s_dst = false;
    static char s_off[12];

    // "UTC+05:45" as the slider prints it, from minutes east of UTC.
    static const char* offset_text() {
        int a = s_minutes < 0 ? -s_minutes : s_minutes;
        int p = 0;
        s_off[p++] = 'U'; s_off[p++] = 'T'; s_off[p++] = 'C';
        s_off[p++] = s_minutes < 0 ? '-' : '+';
        s_off[p++] = (char)('0' + (a / 60) / 10); s_off[p++] = (char)('0' + (a / 60) % 10);
        s_off[p++] = ':';
        s_off[p++] = (char)('0' + (a % 60) / 10); s_off[p++] = (char)('0' + (a % 60) % 10);
        s_off[p] = 0;
        return s_off;
    }

    static void commit_manual() { ClockUI::SetManual(s_minutes, s_dst); }

    static void refresh() {
        int from = 0;
        for (int i = 0; i < kRows; i++) {
            int h = ClockUI::FindLike(s_query, from);
            if (h < 0) { for (; i < kRows; i++) s_hits[i] = -1; break; }
            s_hits[i] = h; from = h + 1;
        }
        s_sel = 0;
        while (s_sel < kRows && s_hits[s_sel] < 0) s_sel++;
        if (s_sel >= kRows) s_sel = -1;
    }
    static void open() {
        s_open = true; s_query[0] = 0; s_sel = 0;
        s_manual = ClockUI::Zone()[0] == 0;
        s_minutes = ClockUI::ManualMinutes();
        s_dst = ClockUI::ManualDst();
        refresh();
    }
    static void close() { s_open = false; s_query[0] = 0; }
}

void language_on_show(){ load(); s_ntp = Sntp::Enabled(); TzPick::close(); }

// days since 1970 to a date, proleptic gregorian
void civil(int64_t z, int* y, int* m, int* d){
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097, doe = z - era * 146097, yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    *d = (int)(doy - (153 * mp + 2) / 5 + 1); *m = (int)(mp < 10 ? mp + 3 : mp - 9);
    *y = (int)(yoe + era * 400 + (*m <= 2 ? 1 : 0));
}
const char* const kDays[7] = { "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday", "Sunday" };
const char* const kMonths[12] = { "January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December" };
void two(char* b, int v, int cap){ char t[3] = { (char)('0' + v / 10 % 10), (char)('0' + v % 10), 0 }; StrApp(b, t, cap); }

// the time as it will be written everywhere, large: every choice below shows here at once
void clock_face(){
    Rect r = Wide(118);
    if(!r.w || !Drawing()) return;
    int64_t now = ClockUI::LocalSeconds();
    Graphics::RequestFrameAt(Timer::GetRealMs() + (uint32_t)(60 - (now % 60 + 60) % 60) * 1000u + 20u);
    char t[24];
    ClockText((int)(((now % 86400) + 86400) % 86400 / 60), t, 24);
    const int face = SKit::L().ctl == 5 ? 2 : (SKit::L().title_face >= 3 ? SKit::L().title_face : 1);
    SKit::TextIn(r.x, r.y + 6, 62.0f, t, T().text, face);
    int64_t day = now >= 0 ? now / 86400 : (now - 86399) / 86400;
    int y, m, d; civil(day, &y, &m, &d);
    char s[80], n[8];
    StrCpy(s, kDays[(int)(((day + 3) % 7 + 7) % 7)], 80);
    if(s_datefmt == 2){ StrApp(s, ", ", 80); IntToStr(y, n, 8); StrApp(s, n, 80); StrApp(s, "-", 80); two(s, m, 80); StrApp(s, "-", 80); two(s, d, 80); }
    else {
        IntToStr(d, n, 8);
        if(s_datefmt == 0){ StrApp(s, " ", 80); StrApp(s, n, 80); StrApp(s, " ", 80); StrApp(s, kMonths[m - 1], 80); StrApp(s, " ", 80); }
        else { StrApp(s, ", ", 80); StrApp(s, kMonths[m - 1], 80); StrApp(s, " ", 80); StrApp(s, n, 80); StrApp(s, ", ", 80); }
        IntToStr(y, n, 8); StrApp(s, n, 80);
    }
    Text(r.x + 3, r.y + 86, 15.0f, s, T().text2);
}

void utc_text(int32_t off, bool dst, char* b, int cap){
    int a = off < 0 ? -off : off; char h[8];
    StrCpy(b, off < 0 ? "UTC-" : "UTC+", cap); IntToStr(a / 3600, h, 8); StrApp(b, h, cap);
    if(a % 3600 / 60){ StrApp(b, ":", cap); two(b, a % 3600 / 60, cap); }
    if(dst) StrApp(b, ", summer time", cap);
}

void language_build(){
    clock_face();

    // the internet clock (net/sntp.cpp): on by default, kurono.ntp=0 still wins at boot
    Group("Clock");
    {
        char buf[64];
        if(Toggle("Set by the internet", &s_ntp)) Sntp::SetEnabled(s_ntp);
        const char* zn = ClockUI::Zone();
        int32_t off = 0; bool dst = false; const char* ab = "UTC"; char hhmm[8] = "--:--", z[32];
        ClockUI::Now(hhmm, sizeof hhmm, &off, &dst, &ab);
        utc_text(off, dst, z, 32);
        // "America/New_York" reads as "New York"
        char city[48]; { const char* q = zn; for(const char* p = zn; *p; p++) if(*p == '/') q = p + 1; StrCpy(city, q, 48); for(int i = 0; city[i]; i++) if(city[i] == '_') city[i] = ' '; }
        if(Nav("Time zone", zn[0] ? city : z, zn[0] ? z : nullptr)){ if(TzPick::s_open) TzPick::close(); else { TzPick::open(); EditNext(); } }
        if(TzPick::s_open){
            if(TextField("Find a city", TzPick::s_query, 32, "Dhaka, Denver, Berlin")) TzPick::refresh();
            for(int i = 0; i < TzPick::kRows; i++){
                int h = TzPick::s_hits[i];
                if(h < 0) break;
                const char* nm = ClockUI::NameAt(h);
                int32_t o2 = 0; bool d2 = false; const char* a2 = "";
                if(ClockUI::Describe(h, &o2, &d2, &a2)) utc_text(o2, d2, z, 32); else z[0] = 0;
                PushId(i);
                bool hit = Nav(nm ? nm : "?", z);
                PopId();
                if(hit){ ClockUI::SetZone(nm); TzPick::close(); break; }
            }
            // a zone is a name; a manual clock is a number of minutes east of UTC plus
            // the summer-time box.
            TzPick::s_manual = ClockUI::Zone()[0] == 0;
            if(Toggle("By hand", &TzPick::s_manual, "A fixed distance from UTC, without summer time rules")){
                if(TzPick::s_manual) TzPick::commit_manual(); else ClockUI::SetZone("UTC");
            }
            if(TzPick::s_manual){
                if(Slider("Offset", &TzPick::s_minutes, -720, 840, 15, TzPick::offset_text()) && Committed()) TzPick::commit_manual();
                if(Toggle("Summer time now", &TzPick::s_dst)) TzPick::commit_manual();
            }
        }
        if(s_ntp){
            int ago = Sntp::SecondsSinceSync();
            if(ago < 0) StrCpy(buf, "Not yet", 64);
            else if(ago < 60) StrCpy(buf, "Just now", 64);
            else if(ago < 7200){ IntToStr(ago / 60, buf, 64); StrApp(buf, ago < 120 ? " minute ago" : " minutes ago", 64); }
            else { IntToStr(ago / 3600, buf, 64); StrApp(buf, " hours ago", 64); }
            if(Button("Last set", "Set it now", BTN_SECONDARY, buf)) Sntp::RequestSync();
        }
    }
    EndGroup();

    Group("Region", "Sets the formats. Change any of them on its own.");
    const char* rnames[16];
    for(int i = 0; i < kRegionCount && i < 16; i++) rnames[i] = kRegions[i].name;
    if(Dropdown("Country", rnames, kRegionCount, &s_region)){
        const Region& rg = kRegions[s_region];
        UIConfig::Set("locale.region", rg.id, true);
        s_h24 = rg.h24; s_datefmt = rg.datefmt; s_week = rg.weekstart;
        UIConfig::SetInt("clock.24h", s_h24 ? 1 : 0, true);
        UIConfig::SetInt("locale.datefmt", s_datefmt, true);
        UIConfig::SetInt("locale.weekstart", s_week, true);
        UIConfig::Save();
    }
    if(Toggle("24 hour clock", &s_h24)){ UIConfig::SetInt("clock.24h", s_h24 ? 1 : 0, true); UIConfig::Save(); }
    static const char* const kDate[3] = { "27 Dec", "Dec 27", "2026-12-27" };
    if(Segmented("Date", kDate, 3, &s_datefmt)){ UIConfig::SetInt("locale.datefmt", s_datefmt, true); UIConfig::Save(); }
    static const char* const kWeek[2] = { "Monday", "Sunday" };
    if(Segmented("Week starts on", kWeek, 2, &s_week)){ UIConfig::SetInt("locale.weekstart", s_week, true); UIConfig::Save(); }
    Info("Language", "English");
    EndGroup();
}

}  // namespace

extern const SettingsModule g_language_module = {
    "language", "Language & Time", "", language_on_show, nullptr, nullptr, nullptr, language_build
};
// end of file.
