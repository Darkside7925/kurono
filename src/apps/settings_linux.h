//  kurono os - settings > linux: the bits the desktop needs
//  the linux page (settings_mod_linux.cpp) owns the "linux.*" ui.conf keys.
//  the dock asks here whether the Alpine tile is shown and which guest apps
//  were pinned to it.
#pragma once
#include "../kernel/types.h"

namespace LinuxSettings {
    // false while linux is turned off: the dock hides the Alpine tile
    bool ShowLinuxTile();
    // guest apps pinned with "show in dock" (persisted, so they show before
    // the vm runs). name is the .desktop Name.
    int  DockAppCount();
    const char* DockAppName(int i);
    // start the vm if needed, then the app (asynchronous)
    void LaunchDockApp(int i);
    // the Alpine tile / terminal while linux is off: open the linux page
    void OpenPage();
    // opens a new linux terminal window: foot in the guest, installed on first use when the image
    // lacks it. it goes through the agent's run path, so it shows as its own kurono window over the
    // wayland bridge. the vm is started when it is off, and the call waits for the agent. cmd, if
    // given, runs first in the login shell of the new terminal.
    bool LaunchTerminal(const char* cmd = nullptr);
    // the same dock slots "Show in dock" uses (linux.dock0..7), for the Store: false when the dock is
    // full or the command is longer than a slot holds (47 chars)
    bool DockSet(const char* name, const char* exec, bool on);
    bool DockHas(const char* exec);
}

// end of file.
