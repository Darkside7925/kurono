#include "theme_tour.h"
#include "theme.h"
#include "desktop.h"
#include "control_center.h"
#include "notification.h"
#include "lockscreen.h"
#include "window_manager.h"
#include "../drivers/graphics.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../system/ui_config.h"

// kurono.themetour=<ids or all>: walk the themes, both modes and every shell scene,
// and name each held frame on the serial log so a host script can photograph it.
namespace ThemeTour {
static char want[96];
static bool on;
static int theme = -1, mode, scene;
static uint32_t since, late;
static uint32_t hold = 1600;
static bool set, told, painted;

enum { DESK, LAUNCH, CENTER, TOAST, LOCK, LOGIN, SETTINGS, SCENES };
static const char* const names[] = { "desktop","launcher","cc","toast","lock","login","settings" };
static uint8_t scenes = 0x7f;

void Configure(const char* list, const char* only, int ms) {
    int n = 0;
    while (list[n] && n < (int)sizeof(want)-1) { want[n] = list[n]; ++n; }
    want[n] = 0;
    on = n > 0;
    if (ms >= 300) hold = ms;
    if (!only[0] || (only[0] == 'a' && only[1] == 'l')) return;
    scenes = 0;
    for (int s = 0; s < SCENES; ++s)
        for (const char* p = only; *p; ++p) {
            int k = 0;
            while (names[s][k] && p[k] == names[s][k]) ++k;
            if (!names[s][k] && (!p[k] || p[k] == '+') && (p == only || p[-1] == '+')) scenes |= 1<<s;
        }
}

static bool wanted(const char* id) {
    if (want[0] == 'a' && want[1] == 'l') return true;
    for (const char* p = want; *p; ++p) {
        int k = 0;
        while (id[k] && p[k] == id[k]) ++k;
        if (!id[k] && (p == want || p[-1] == '+')) return true;
    }
    return false;
}

static Window* settings() {
    Window* w = WindowManager::GetFocusedWindow();
    return w && w->title[0] == 'S' && w->title[1] == 'e' ? w : nullptr;
}

static void leave() {
    if (scene == LAUNCH) Taskbar::ShowStartMenu(false);
    if (scene == CENTER) ControlCenter::Close();
    if (scene == TOAST) NotificationManager::Clear();
    if (scene == LOCK || scene == LOGIN) { Graphics::MarkFullScreenDirty(); Graphics::MarkUIDirty(); }
    if (scene == SETTINGS) if (Window* w = settings()) WindowManager::UserCloseWindow(w->id);
}

static void enter() {
    painted = false;
    if (scene == LAUNCH) Taskbar::ShowStartMenu(true);
    if (scene == CENTER) ControlCenter::Open();
    if (scene == TOAST) NotificationManager::Post("Build finished", "kurono.elf is ready, 33 MB. Took 41 seconds.", NotificationManager::ICON_SUCCESS, 60000);
    if (scene == SETTINGS) DesktopEnvironment::LaunchSettings();
}

static void say(const char* what) {
    SerialLogger::Log("[tour] ");
    SerialLogger::Log(what);
}

bool Running() { return on; }

static bool lock_scene() { return on && theme >= 0 && (scene == LOCK || scene == LOGIN); }

bool Step() {
    if (!lock_scene()) return false;
    if (!painted) {
        painted = true;
        LockScreen::PaintForTest(scene == LOGIN);
        Graphics::MarkFullScreenDirty();
        Graphics::SwapBuffers();
    }
    return true;
}

void Tick() {
    if (!on) return;
    uint32_t now = Timer::GetRealMs();
    if (theme < 0) {
        if (!since) since = now;
        if (now-since < 2500) return;
        DesktopEnvironment::LaunchFileBrowser();
        DesktopEnvironment::LaunchTerminal();
        theme = mode = 0; scene = -1; set = false;
        since = now;
    }
    if (scene < 0) {
        while (theme < Theme::Count() && !wanted(Theme::At(theme)->id)) ++theme;
        if (theme >= Theme::Count()) {
            on = false;
            Theme::Set("kurono");
            say("done\r\n");
            return;
        }
        if (!set) {
            Theme::Set(Theme::At(theme)->id);
            UIConfig::Set("ui.appearance",mode ? "dark" : "light",false);
            set = true;
            since = now;
        }
        if (Theme::Pending() || Theme::Switching() || now-since < 900) return;
        scene = 0;
        while (scene < SCENES && !(scenes>>scene & 1)) ++scene;
        enter();
        since = now; told = false;
    }
    if (scene < SCENES) {
        // a ring-3 app needs a moment to open and draw
        if (scene == SETTINGS && !told && !settings() && now-since < 9000) { late = now; return; }
        if (scene == SETTINGS && !told && now-late < 700) return;
        if (scene == SETTINGS && !told) since = now-hold/2-1;
        if (!told && now-since > hold/2) {
            told = true;
            say(Theme::Cur().id);
            SerialLogger::Log(mode ? "-dark-" : "-light-");
            SerialLogger::Log(names[scene]);
            SerialLogger::Log("\r\n");
        }
        if (now-since < hold) return;
        leave();
        do ++scene; while (scene < SCENES && !(scenes>>scene & 1));
        if (scene < SCENES) enter();
        since = now; told = false;
    }
    if (scene >= SCENES) {
        scene = -1; set = false;
        if (++mode > 1) { mode = 0; ++theme; }
    }
    return;
}
}
