// power settings: power mode mapped onto the cpufreq governors, live clocks and the
// power source. the battery section shows level, estimate, history and saver controls.
#include "../system/battery.h"   // battery level
#include "../system/power_saver.h"
#include "../system/battery_history.h"
#include "system_settings.h"
#include "settings_kit.h"
#include "../system/ui_config.h"
#include "../hal/cpufreq.h"
#include "../drivers/graphics.h"
#include "../drivers/timer.h"

using namespace SettingsUI;

// segment order left to right; plan values match power.plan (0 perf, 1 bal, 2 saver).
static const char* kModes[] = { "Saving", "Balanced", "Fast" };
static const int   kModePlan[] = { 2, 1, 0 };
static const char* kModeDesc[] = {
    "Lowest clocks, quietest and coolest",
    "Clocks follow the work",
    "Highest clocks all the time",
};
static int s_mode = 1;

// battery saver page state, refreshed from the live values on every build
static bool s_saver = false;
static bool s_auto = true;
static int  s_thr = 20;
static int  s_crit = 0;
static const char* kCritItems[] = { "Do nothing", "Sleep", "Shut down" };

// screen and lock (src/system/screen_power.*). minutes, 0 = never
static const char* kOffItems[] = { "Never", "1 minute", "2 minutes", "5 minutes", "10 minutes", "15 minutes", "30 minutes", "1 hour" };
static const int   kOffMin[]   = { 0, 1, 2, 5, 10, 15, 30, 60 };
static const char* kLidItems[] = { "Do nothing", "Turn off the screen", "Sleep", "Shut down" };
static const char* kBtnItems[] = { "Shut down", "Turn off the screen", "Do nothing" };

static CPUFreq::Governor plan_gov(int plan){
    return plan == 0 ? CPUFreq::GOV_PERFORMANCE : (plan == 2 ? CPUFreq::GOV_POWERSAVE : CPUFreq::GOV_ONDEMAND);
}

static void power_on_show(){
    int n = CPUFreq::CPUCount();
    int plan = 1;
    if(n > 0){
        CPUFreq::Governor g = CPUFreq::GetGovernor(0);
        plan = g == CPUFreq::GOV_PERFORMANCE ? 0 : (g == CPUFreq::GOV_POWERSAVE ? 2 : 1);
    }
    plan = UIConfig::Int("power.plan", plan);
    s_mode = 1;
    for(int i = 0; i < 3; i++) if(kModePlan[i] == plan) s_mode = i;
}

namespace {

const int GRAPH_H = 196;

// the history graph: one column per 10 minute slot, the newest on the right.
// green = charging, red = at or under the saver level, accent otherwise.
// summary out: lowest and highest level seen, average drain in percent per hour
// (-1 when there is no run of discharging slots to measure).
struct HistSum { int n_valid; int lo; int hi; int drain_x10; };

HistSum history_sum(){
    HistSum s = { 0, 101, -1, -1 };
    int n = BatteryHistory::BucketCount();
    int drop = 0, slots = 0, prev = -1;
    for(int i = 0; i < n; i++){
        int p = 0; bool chg = false;
        bool ok = BatteryHistory::Bucket(i, &p, &chg) && p >= 0;
        if(!ok){ prev = -1; continue; }
        s.n_valid++;
        if(p < s.lo) s.lo = p;
        if(p > s.hi) s.hi = p;
        if(chg){ prev = -1; continue; }
        if(prev >= 0 && p <= prev){ drop += prev - p; slots++; }
        prev = p;
    }
    if(slots >= 3) s.drain_x10 = drop * 600 / slots / 10;   // % per hour, one decimal as x10
    if(s.n_valid == 0){ s.lo = 0; s.hi = 0; }
    return s;
}

void graph_row(int thr){
    Rect r = Wide(GRAPH_H, true);
    if(r.w == 0 || !Drawing()) return;
    const SettingsUI::Theme& t = T();
    int n = BatteryHistory::BucketCount();

    int lab_w = 34;                       // room for the % labels
    int gx = r.x;
    int gw = r.w - lab_w;
    int gy = r.y + 14;
    int gh = r.h - 14 - 44;
    if(gw < 40 || gh < 30) return;

    // plot area and grid: 0, 50 and 100 %
    static const int marks[3] = { 100, 50, 0 };
    for(int k = 0; k < 3; k++){
        int y = gy + gh - (marks[k] * (gh - 1)) / 100;
        FillRound(gx, y, gw, 1, 0, Mix(t.bg, t.text, 40), 255);
        char lb[8]; IntToStr(marks[k], lb, 8); StrApp(lb, "%", 8);
        int tw = TextWidth(12.0f, lb);
        Text(r.x + r.w - tw, y - 8, 12.0f, lb, t.text2);
    }
    // the saver level
    {
        int y = gy + gh - (thr * (gh - 1)) / 100;
        FillRound(gx, y, gw, 1, 0, t.warn, 150);
    }

    if(n <= 0){
        const char* m = "No history yet. The level is saved every minute.";
        int tw = TextWidth(13.0f, m);
        Text(gx + (gw - tw) / 2, gy + gh / 2 - 8, 13.0f, m, t.text3);
    } else {
        int inner = gw;
        for(int i = 0; i < n; i++){
            int p = 0; bool chg = false;
            if(!BatteryHistory::Bucket(i, &p, &chg) || p < 0) continue;
            if(p > 100) p = 100;
            int x0 = gx + (i * inner) / n;
            int x1 = gx + ((i + 1) * inner) / n;
            int bw = x1 - x0 - (x1 - x0 >= 4 ? 1 : 0);
            if(bw < 1) bw = 1;
            int h = (p * (gh - 8)) / 100;
            if(h < 2) h = 2;
            uint32_t c = chg ? t.success : (p <= thr ? t.danger : t.accent);
            FillRound(x0, gy + gh - 4 - h, bw, h, bw >= 3 ? 1 : 0, c, 255);
        }
    }

    // time axis: relative, the clock may be unset
    static const char* ax[5] = { "24 h ago", "18 h", "12 h", "6 h", "Now" };
    for(int k = 0; k < 5; k++){
        int tw = TextWidth(12.0f, ax[k]);
        int cx = gx + 4 + (k * (gw - 8)) / 4;
        int x = cx - tw / 2;
        if(k == 0) x = gx;
        if(k == 4) x = gx + gw - tw;
        Text(x, gy + gh + 6, 12.0f, ax[k], t.text2);
    }
    int ly = r.y + r.h - 16;
    int lx = gx;
    struct { const char* s; uint32_t c; } lg[3] = {
        { "On battery", t.accent }, { "Charging", t.success }, { "Low", t.danger } };
    for(int k = 0; k < 3; k++){
        Disc((float)lx + 4.0f, (float)ly + 6.0f, 4.0f, lg[k].c, 255);
        int tw = Text(lx + 12, ly, 12.0f, lg[k].s, t.text2);
        (void)tw;
        lx += 12 + TextWidth(12.0f, lg[k].s) + 16;
    }
}

void text_pct_hour(int x10, char* out, int cap){
    char a[16], b[8];
    IntToStr(x10 / 10, a, 16);
    IntToStr(x10 % 10, b, 8);
    StrCpy(out, a, cap); StrApp(out, ".", cap); StrApp(out, b, cap); StrApp(out, "% an hour", cap);
}

// one row per action the saver really has on (the '|' list from the kernel)
void caps_rows(){
    char caps[160];
    PowerSaver::Describe(caps, (int)sizeof(caps));
    int n = 0;
    char* p = caps;
    while(*p){
        char* q = p;
        while(*q && *q != '|') q++;
        char save = *q; *q = 0;
        if(*p){ Info(n == 0 ? "What it does" : "", p); n++; }
        if(!save) break;
        p = q + 1;
    }
}

}  // namespace

// power mode and processor: the top of the page on a machine without a battery,
// below the battery groups on one with a battery
static void mode_groups(){
    int n = CPUFreq::CPUCount();
    char buf[64], nb[16];
    if(n > 0){
        Group("Processor");
        if(Segmented("Speed", kModes, 3, &s_mode, kModeDesc[s_mode])){
            int plan = kModePlan[s_mode];
            for(int i = 0; i < n; i++) CPUFreq::SetGovernor((uint32_t)i, plan_gov(plan));
            UIConfig::SetInt("power.plan", plan, true);
            UIConfig::Save();
        }
        const CPUFreq::CPUInfo* ci = CPUFreq::GetCPU(0);
        if(ci){
            // 0 = the cpu does not say
            if(ci->cur_mhz > 0){ IntToStr((int)ci->cur_mhz, buf, 64); StrApp(buf, " MHz", 64); Info("Right now", buf); }
            if(ci->base_mhz > 0){
                IntToStr((int)ci->base_mhz, buf, 64); StrApp(buf, " MHz", 64);
                if(ci->turbo_mhz > ci->base_mhz){ StrApp(buf, ", up to ", 64); IntToStr((int)ci->turbo_mhz, nb, 16); StrApp(buf, nb, 64); StrApp(buf, " MHz", 64); }
                Info("Made for", buf);
            }
            IntToStr((int)ci->recent_load_pct, buf, 64); StrApp(buf, "%", 64);
            Info("Busy", buf);
        }
        EndGroup();
    }
}

static void off_row(const char* label, const char* key, int def){
    int m = UIConfig::Int(key, def), sel = 0;
    for(int i = 0; i < 8; i++) if(kOffMin[i] <= m) sel = i;
    if(Dropdown(label, kOffItems, 8, &sel, nullptr)){
        UIConfig::SetInt(key, kOffMin[sel], true);
        UIConfig::Save();
    }
}

static void choice_row(const char* label, const char* key, const char** items, int n, int def, const char* sub){
    int sel = UIConfig::Int(key, def);
    if(sel < 0 || sel >= n) sel = def;
    if(Dropdown(label, items, n, &sel, sub)){
        UIConfig::SetInt(key, sel, true);
        UIConfig::Save();
    }
}

static void screen_group(bool laptop){
    Group("Screen", "Programs go on while it is off. Any key wakes it.");
    off_row(laptop ? "Off after, plugged in" : "Off after", "power.off_ac", 15);
    if(laptop) off_row("Off after, on battery", "power.off_battery", 5);
    bool lock = UIConfig::Bool("power.off_lock", true);
    if(Toggle("Ask for the password after that", &lock)){
        UIConfig::SetInt("power.off_lock", lock ? 1 : 0, true);
        UIConfig::Save();
    }
    if(laptop) choice_row("Closing the lid", "power.lid", kLidItems, 4, 1, "Not while a second screen is on");
    choice_row("Power button", "power.button", kBtnItems, 3, 0, nullptr);
    EndGroup();
}

static void battery_groups(){
    char buf[64];
    const bool charging = Battery::GetState() == Battery::S_CHARGING || Battery::GetState() == Battery::S_FULL;
    s_saver = PowerSaver::On();   // effective state, so the switch can turn an auto-on saver off
    s_auto = PowerSaver::Auto();
    s_thr = PowerSaver::Threshold();
    s_crit = (int)PowerSaver::GetCriticalAction();
    if(s_crit < 0 || s_crit > 2) s_crit = 0;

    // the level in one glance, then the last 24 hours
    Rect r = Wide(74);
    if(r.w && Drawing()){
        const Theme& t = T();
        char pc[16], d[64]; IntToStr(Battery::Percent(), pc, 16); StrApp(pc, "%", 16);
        const int face = SKit::L().title_face >= 3 ? SKit::L().title_face : 1;
        SKit::TextIn(r.x, r.y, 52.0f, pc, Battery::Percent() > s_thr ? t.text : t.danger, face);
        const int x = r.x + SKit::TextW(52.0f, pc, face) + 20;
        Text(x, r.y + 14, 15.0f, charging ? (Battery::GetState() == Battery::S_FULL ? "Full, plugged in" : "Charging") : "On battery", t.text, true);
        // no estimate yet: Describe is just the percent again, say nothing twice
        Battery::Describe(d, (int)sizeof(d));
        if(StrLen(d) > StrLen(pc)) Text(x, r.y + 36, 14.0f, d, t.text2);
    }
    HistSum hs = history_sum();
    graph_row(s_thr);

    Group("Battery saver", "A slower processor, a still wallpaper, 60 pictures a second and a slightly darker screen.");
    if(Toggle("Now", &s_saver, charging ? "Starts when the charger is out" : nullptr)) PowerSaver::SetManual(s_saver);
    if(Toggle("By itself when the battery is low", &s_auto)) PowerSaver::SetAuto(s_auto);
    if(s_auto){
        char tx[8]; IntToStr(s_thr, tx, 8); StrApp(tx, "%", 8);
        if(Slider("Below", &s_thr, 5, 50, 5, tx) && Committed()) PowerSaver::SetThreshold(s_thr);
    }
    if(Dropdown("At 5%", kCritItems, 3, &s_crit, s_crit == 0 ? "Only a warning" : "After a minute in which you can stop it"))
        PowerSaver::SetCriticalAction((PowerSaver::CriticalAction)s_crit);
    caps_rows();
    EndGroup();

    if(hs.n_valid > 0){
        Group("Last 24 hours");
        char a[24], b[12];
        IntToStr(hs.lo, a, 24); StrApp(a, "% and ", 24); IntToStr(hs.hi, b, 12); StrApp(a, b, 24); StrApp(a, "%", 24);
        Info("Between", a);
        if(hs.drain_x10 >= 0){ text_pct_hour(hs.drain_x10, buf, 64); Info("Used", buf); }
        if(Button("The record", "Clear", BTN_DESTRUCTIVE)) BatteryHistory::Clear();
        EndGroup();
    }
}

static void power_build(){
    // the info snapshot (ring 3) refreshes only on frames: keep the level, the graph and the
    // saver in step while the page is open
    Graphics::RequestFrameAt(Timer::GetRealMs() + 2000);

    if(Battery::Present()){
        battery_groups();       // the reason to open the page on a laptop: first
        screen_group(true);
        mode_groups();
        return;
    }
    screen_group(false);
    mode_groups();
}

extern const SettingsModule g_power_module = {
    "power", "Power", "", power_on_show, nullptr, nullptr, nullptr, power_build
};
// end of file.
