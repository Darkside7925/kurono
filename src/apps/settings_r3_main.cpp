// settings_r3_main.cpp: the ring-3 entry point of Settings. the shell itself is the
// kernel's own system_settings.cpp compiled with KUI_BACKEND_WAYLAND.
#include "system_settings.h"
#include "../kui/kui.h"
#include "../kui/ring3/kui_r3_settings.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int, char**){
    const char* probe = getenv("KURONO_SETTINGS_AUTH_PROBE");
    if(probe){
        static const char* acts[] = { "hw.set", "hw.reset", "gfx.start", "gfx.remove", "lg.start" };
        int bad = 0;
        for(unsigned i = 0; i < sizeof(acts) / sizeof(acts[0]); i++){
            bool ok = SettingsBridge::AuthProbe(acts[i], "__authprobe");
            char b[96];
            int n = snprintf(b, sizeof(b), "[btauthprobe] %s rc=%d\n", acts[i], ok ? 1 : 0);
            if(n > 0) (void)!write(2, b, (size_t)n);
            if(!ok) bad++;
        }
        return bad ? 1 : 0;
    }
    char page[32];
    page[0] = 0;
    int pr = kui::Fs::ReadFile("/system/run/kui/settings-page", page, (int)sizeof(page) - 1);
    if(pr > 0){
        if(pr >= (int)sizeof(page)) pr = (int)sizeof(page) - 1;
        page[pr] = 0;
        int n = 0;
        while(page[n] && page[n] != '\n' && page[n] != '\r') n++;
        page[n] = 0;
        kui::Fs::Remove("/system/run/kui/settings-page");
    }
    SettingsBridge::Refresh();
    if(page[0]) SystemSettings::OpenPage(page);
    else SystemSettings::Open();
    return kui::RunLoop();
}

// end of file.
