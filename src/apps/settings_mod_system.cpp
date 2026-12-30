//  kurono os - settings module: system
//  a new version of Kurono and the way back, recovery, and memory with KMemX
//  compression (enable, pool size, aggressiveness, live statistics).
#include "system_settings.h"
#include "../kernel/pmm.h"
#include "../system/sysupdate.h"
#include "../system/ui_config.h"
#include "../kernel/kmemx.h"
#include "../system/kernel_slots.h"
#include "../system/recovery_restart.h"
#include "../drivers/graphics.h"
#include "../drivers/timer.h"

using namespace SettingsUI;

static bool s_kmx = false;
static int  s_pool = 20;
static int  s_aggr = 6;        // 0..12, maps to generation threshold 16..4

// "328 MB", "1.2 GB"
static void size_str(uint64_t bytes, char* out, int cap){
    if(bytes >= 1024ull * 1024ull * 1024ull){
        unsigned long long tenths = (bytes * 10ull + 536870912ull) / 1073741824ull;
        IntToStr((int)(tenths / 10ull), out, cap); StrApp(out, ".", cap);
        char nb[16]; IntToStr((int)(tenths % 10ull), nb, 16); StrApp(out, nb, cap); StrApp(out, " GB", cap);
        return;
    }
    unsigned long long mb = (bytes + 524288ull) / 1048576ull;
    if(mb == 0){ StrCpy(out, "0 MB", cap); return; }
    IntToStr((int)mb, out, cap); StrApp(out, " MB", cap);
}

static void system_on_show(){
    s_kmx = KMemX::IsEnabled();
    s_pool = KMemX::PoolPct();
    if(s_pool < 10) s_pool = 10;
    if(s_pool > 40) s_pool = 40;
    int thr = KMemX::Threshold();
    if(thr < 4) thr = 4;
    if(thr > 16) thr = 16;
    s_aggr = 16 - thr;
}

static void system_build(){
    char buf[96], nb[16];

    // kurono itself: the signed set next to the running one (system/sysupdate.cpp)
    Group("Kurono", "A new version is put next to this one. If it does not reach the desktop, this one starts again.");
    {
        SysUpdate::Status st;
        SysUpdate::GetStatus(&st);
        SysUpdate::RunningVersion(buf, 96);
        Info("This version", buf);
        if(st.busy){
            if(Drawing()) Graphics::RequestFrameAt(Timer::GetRealMs() + 250);
            IntToStr(st.pct, nb, 16); StrApp(nb, "%", 16);
            Meter("Updating", nb, st.pct, st.msg);
        } else {
            if(Button("Update", "Look and install", BTN_PRIMARY, st.msg[0] ? st.msg : nullptr)) SysUpdate::Request(SysUpdate::OP_INSTALL);
            if(st.restart_needed && Button("Ready", "Restart now", BTN_PRIMARY)) SysUpdate::Restart();
            if(SysUpdate::CanGoBack() && Button("Version before", "Go back", BTN_SECONDARY, "Restarts into it")) SysUpdate::Request(SysUpdate::OP_BACK);
        }
    }
    EndGroup();

    // kurono versions (A/B) and recovery.
    Group("Recovery", "Also with R held down while the computer starts.");
    {
        static char slots[120];
        KernelSlots::Describe(slots, (int)sizeof(slots));
        if(Button("Repair, restore, go back", "Restart into Recovery", BTN_SECONDARY)) RecoveryRestart();
        if(slots[0]) Info("Kernels", slots);
    }
    EndGroup();

    Group("Memory");
    {
        const uint64_t total = PMM::GetTotalMemory(), used = PMM::GetUsedFrames() * PAGE_SIZE;
        char a[24]; size_str(used, buf, 96); size_str(total, a, 24); StrApp(buf, " of ", 96); StrApp(buf, a, 96);
        Meter("In use", buf, total ? (int)(used * 100 / total) : 0);
        if(Toggle("Squeeze memory nobody has used for a while", &s_kmx)){
            if(s_kmx){ if(!KMemX::Enable()) s_kmx = false; }
            else KMemX::Disable();
        }
        if(s_kmx){
            IntToStr(s_pool, buf, 96); StrApp(buf, "% of memory", 96);
            if(Slider("Room for it", &s_pool, 10, 40, 1, buf) && Committed()){
                KMemX::SetPoolPct(s_pool);
                UIConfig::SetInt("kmemx.pool_pct", s_pool, true);
                UIConfig::Save();
                KMemX::WriteConfFile();
            }
            const char* ag = s_aggr < 4 ? "Late" : (s_aggr < 9 ? "Balanced" : "Early");
            if(Slider("When", &s_aggr, 0, 12, 1, ag) && Committed()){
                KMemX::SetThreshold(16 - s_aggr);
                UIConfig::SetInt("kmemx.threshold", 16 - s_aggr, true);
                UIConfig::Save();
                KMemX::WriteConfFile();
            }
            const KMemX::Stats& st = KMemX::GetStats();
            size_str(st.pool_used, buf, 96); size_str(st.pool_bytes, a, 24); StrApp(buf, " of ", 96); StrApp(buf, a, 96);
            Info("Room used", buf);
            size_str(st.bytes_saved, buf, 96);
            if(st.bytes_saved > 1048576ull){ int r = KMemX::RatioX100(); StrApp(buf, ", at ", 96); IntToStr(r / 100, a, 24); StrApp(buf, a, 96); StrApp(buf, ".", 96); IntToStr(r % 100 / 10, a, 24); StrApp(buf, a, 96); StrApp(buf, " to 1", 96); }
            Info("Won back", buf);
        }
    }
    EndGroup();

    Group("More");
    if(Nav("Apps and their updates")) GoTo("apps");
    if(Nav("Linux programs")) GoTo("linux");
    EndGroup();
}

extern const SettingsModule g_system_module = {
    "system", "System", "", system_on_show, nullptr, nullptr, nullptr, system_build
};
// end of file.
