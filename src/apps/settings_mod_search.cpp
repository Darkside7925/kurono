//  kurono os - settings module: search
//  universal search (super+space): index files on or off, the folders that are
//  left out, how big the index is, and clearing the recent searches. built twice
//  (kernel and ring-3 Settings): the three ui.conf keys go through UIConfig, the
//  numbers and the clear action through SearchStats (src/ui/search_panel.h).
#include "system_settings.h"
#include "settings_kit.h"
#include "../ui/search_panel.h"
#include "../system/ui_config.h"
#include "../drivers/graphics.h"
#include "../drivers/timer.h"

using namespace SettingsUI;

namespace {

bool s_files = true;
char s_excl[48];   // ui.conf keeps 47 characters of a value
int  s_max_files = 12000;
bool s_cleared = false;

void put_num(char* o, int cap, int v) {
    char t[16]; int n = 0;
    if (v < 0) v = 0;
    if (v == 0) t[n++] = '0';
    while (v > 0 && n < 15) { t[n++] = (char)('0' + v % 10); v /= 10; }
    int i = 0;
    while (n > 0 && i < cap - 1) o[i++] = t[--n];
    o[i] = 0;
}

void put_size(char* o, int cap, int bytes) {
    char num[16];
    const char* unit = " KB";
    int v = bytes / 1024;
    if (bytes >= 1024 * 1024) { v = (bytes + 524288) / (1024 * 1024); unit = " MB"; }
    else if (v == 0) { v = bytes; unit = " bytes"; }
    put_num(num, sizeof(num), v);
    int i = 0;
    for (; num[i] && i < cap - 1; i++) o[i] = num[i];
    for (int k = 0; unit[k] && i < cap - 1; k++, i++) o[i] = unit[k];
    o[i] = 0;
}

void search_on_show() {
    s_files = UIConfig::Int("search.index_files", 1) != 0;
    const char* e = UIConfig::Str("search.exclude", ".cache,.git,node_modules,vmshare");
    int i = 0;
    for (; e && e[i] && i < (int)sizeof(s_excl) - 1; i++) s_excl[i] = e[i];
    s_excl[i] = 0;
    s_max_files = UIConfig::Int("search.max_files", 12000);
    if (s_max_files < 1000) s_max_files = 1000;
    if (s_max_files > 50000) s_max_files = 50000;
    s_cleared = false;
}

void search_build() {
    // the numbers come from the kernel; keep them fresh while the page is open
    Graphics::RequestFrameAt(Timer::GetRealMs() + 1500);

    Group("Files", "Super + Space finds apps, settings and files, and does sums.");
    if (Toggle("Find files by their name", &s_files)) {
        UIConfig::SetInt("search.index_files", s_files ? 1 : 0, true);
        UIConfig::Save();
    }
    char v[40];
    if (s_files) {
        if (TextField("Folders to skip", s_excl, (int)sizeof(s_excl), ".cache,.git") && Submitted()) {
            UIConfig::Set("search.exclude", s_excl, true);
            UIConfig::Save();
        }
        put_num(v, sizeof(v), SearchStats::Files());
        if (!SearchStats::Enabled()) Info("Files known", "Off");
        else if (!SearchStats::Ready()) Info("Files known", "Counting", nullptr, T().warn);
        else Info("Files known", v, nullptr, T().success);
        put_size(v, sizeof(v), SearchStats::Bytes());
        Info("Memory it takes", v);
    }
    EndGroup();

    Group("What you opened", "Things opened from search come first the next time.");
    char r[24];
    const int kept = s_cleared ? 0 : SearchStats::Recents();
    put_num(r, sizeof(r), kept);
    StrApp(r, kept == 1 ? " thing" : " things", 24);
    if (!kept) Info("", "Nothing yet");
    else if (Button(r, "Forget them", BTN_DESTRUCTIVE)) {
        SearchStats::ClearRecents();
        s_cleared = true;
    }
    EndGroup();
}

}  // namespace

extern const SettingsModule g_search_module = {
    "search", "Search", "", search_on_show, nullptr, nullptr, nullptr, search_build
};
// end
