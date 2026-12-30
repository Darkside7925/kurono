//  kurono os - settings module: about
//  the emblem, the version, the machine as a plate of facts, and the ways on to its devices and disks.
#include "system_settings.h"
#include "settings_kit.h"
#include "../system/sysupdate.h"
#include "../drivers/graphics.h"
#include "../drivers/display_mgr.h"
#include "../drivers/cpu_detect.h"
#include "../drivers/gpu_probe.h"
#include "../kernel/pmm.h"
#include "../linux/kls.h"
#include "../linux/linux_kernel.h"

using namespace SettingsUI;

// "Intel(R) Core(TM) Ultra 7 255HX" is written for lawyers
static void plain_name(const char* s, char* d, int cap){
    int n = 0;
    for(int i = 0; s[i] && n < cap - 1; i++){
        if(s[i] == '('){ int k = i; while(s[k] && s[k] != ')') k++; if(s[k] && k - i <= 3){ i = k; continue; } }
        if(s[i] == '@') break;
        if(s[i] == ' ' && (n == 0 || d[n - 1] == ' ')) continue;
        d[n++] = s[i];
    }
    while(n > 0 && d[n - 1] == ' ') n--;
    d[n] = 0;
}
static const char* computer_name(){
    KLSConfig* c = KLS::GetConfig();
    return (c && c->hostname[0]) ? c->hostname : "kurono";
}

static void about_build(){
    char buf[96], nb[16];

    // no box: the emblem at poster size on the page itself, its two pieces come together when the page opens
    Rect r = Wide(236);
    if(r.w && Drawing()){
        const Theme& t = T();
        const int h = 208, w = EmblemW(h), face = SKit::L().title_face >= 3 ? SKit::L().title_face : 1;
        const float e = SKit::Ease(SKit::C.page_ms, 40, 460);
        const int d = (int)((1.0f - e) * 30.0f), x = r.x + 8, y = r.y + 12;
        SKit::PushClip(r.x, r.y, r.w, r.h);
        EmblemPart(0, x + d, y - d, h, t.text);
        EmblemPart(1, x - d, y + d, h, t.text);
        SKit::PopClip();
        const int tx = x + w + 48;
        SKit::TextIn(tx, y + 62, 58.0f, "Kurono", t.text, face);
        Text(tx + 2, y + 136, 15.0f, "Version 0.7.9", t.text);
        Text(tx + 2, y + 160, 12.5f, "\xC2\xA9 2026 Kurono OS", t.text2);
    }

    Group("This computer");
    {
        Info("Name", computer_name());
        const char* brand = CPUDetect::GetBrandString();
        char cpu[96]; plain_name((brand && brand[0]) ? brand : CPUDetect::GetVendorName(), cpu, 96);
        Info("Processor", cpu);
        IntToStr(CPUDetect::GetCoreCount(), buf, 96);
        if(CPUDetect::GetThreadCount() != CPUDetect::GetCoreCount()){ StrApp(buf, " cores, ", 96); IntToStr(CPUDetect::GetThreadCount(), nb, 16); StrApp(buf, nb, 96); StrApp(buf, " threads", 96); }
        Info("Cores", buf);
        uint64_t mb = PMM::GetTotalMemory() / (1024ull * 1024ull);
        if(mb >= 1024){
            IntToStr((int)(mb / 1024), buf, 96);
            if((mb % 1024) * 10 / 1024){ StrApp(buf, ".", 96); IntToStr((int)((mb % 1024) * 10 / 1024), nb, 16); StrApp(buf, nb, 96); }
            StrApp(buf, " GB", 96);
        } else { IntToStr((int)mb, buf, 96); StrApp(buf, " MB", 96); }
        Info("Memory", buf);
        // every chip, the one with the picture first
        const GpuProbeResult& g = GpuProbe::GetResult();
        const int first = g.primary_idx >= 0 && g.primary_idx < g.count ? g.primary_idx : 0;
        for(int k = 0; k < g.count && k < 4; k++){
            const int i = k == 0 ? first : (k <= first ? k - 1 : k);
            plain_name(g.gpus[i].desc[0] ? g.gpus[i].desc : "Display controller", cpu, 96);
            PushId(i); Info(k == 0 ? "Graphics" : "Second graphics", cpu); PopId();
        }
        if(g.count <= 0) Info("Graphics", "Framebuffer");
    }
    if(Nav("All devices")) GoTo("devices");
    if(Nav("Disks and space")) GoTo("storage");
    EndGroup();

    Group("System");
    {
        StrCpy(buf, "Kurono, runs programs for Linux ", 96); StrApp(buf, LinuxKernel::GetVersion(), 96);
        Info("Kernel", buf);
        SysUpdate::RunningVersion(buf, 96);
        Info("Installed set", buf);
        Info("Built for", "x86-64");
    }
    if(Nav("Updates and recovery")) GoTo("system");
    EndGroup();
}

extern const SettingsModule g_about_module = {
    "about", "About", "", nullptr, nullptr, nullptr, nullptr, about_build
};
// end of file.
