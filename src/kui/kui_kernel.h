// kui_kernel.h: the kernel side of libkurono-ui, the hooks the desktop calls
#pragma once
#include <stdint.h>

namespace KuiKernel {
    // once per gui loop pass (DesktopEnvironment::Update): timers, frame requests, focus and
    // pointer-leave edges, closed-window cleanup, theme changes, the ring-3 app install.
    void Pump();
    // raw key edges from InputManager::Poll: specials (arrows, esc, tab, f-keys) and key ups for the
    // focused kui window. printable keys come through the wm char event as before.
    void KeyEvent(int key, bool pressed, bool shift, bool ctrl, bool alt);
    // kurono.r3apps=<list> boot flag: "1"/"all", or names like "calculator" (comma separated).
    void SetRing3Apps(const char* list);
    // kurono.vplay=0: the video player decodes on its own thread only (the old single-thread path).
    void SetVideoLegacy(bool on);
    void SetRing3Flags(uint32_t mask);   // KUI_FLAGS in the ring-3 apps environment
    // true when `name` should run as a ring-3 program (boot flag or ui.conf apps.ring3).
    bool Ring3Wanted(const char* name);
    // start /system/apps/<name> in ring 3 through a detached launcher, or raise its window when it is
    // already running. false = not wanted / not built / no launcher: open the in-kernel one instead.
    bool LaunchRing3(const char* name);
    // the same, passing one validated argument (a path) to the new process; an already running
    // instance does not swallow the request, a second instance is started for a different file.
    bool LaunchRing3WithArg(const char* name, const char* arg);
    // always start another ring-3 instance, never raise the running one. cmd (optional) is a line
    // the new terminal runs first, passed as `-e <cmd>`. false = not wanted / no launcher.
    bool LaunchRing3New(const char* name, const char* cmd);
    // apps that may open several windows on request (today: terminal)
    bool MultiInstance(const char* name);
    // a new window of a multi-instance app: ring 3 if wanted, else the in-kernel build. used by
    // ctrl+shift+n, the dock's "New Window" and `kos term new`. false = not allowed / failed.
    bool OpenNew(const char* name, const char* cmd);
    // publish /system/apps/*, the fonts, the icon art and the theme file for ring-3 kui programs
    void InstallApps();
    const char* AppName(int i);                                         // registry names, nullptr past the end
    bool AppInfo(const char* name, const char** pack83, bool* linked);
    // open a kui app the way the dock does (ring 3 if wanted, else in-kernel)
    void Open(const char* name);
    // the same with one optional argument, e.g. the path a text editor should load
    void OpenArg(const char* name, const char* arg);
    // open a file with the default app for its extension
    bool OpenFile(const char* path);
    bool OpenIn(const char* short_name, const char* path);   // open with one program
    // run a .kcl script in a terminal, with the path checked against the script rules
    bool RunScript(const char* path);
    // ask the desktop to rescan /home/user/Desktop (ring-3 Files after a change there)
    void RefreshDesktop();
    // kurono.kui.open=<name>: the test harness opens it once, 4 s after the desktop is up
    void SetTestOpen(const char* name);
}

// the `kapp <name>` shell command (registered in shell.cpp): runs /system/apps/<name> as a ring-3
// linux process and waits for it, like the other ring-3 commands.
class KuronoShell;
namespace ShellBuiltins { int cmd_kapp(KuronoShell* sh, int argc, const char** argv, char* out, int mx); }

// end of file.
