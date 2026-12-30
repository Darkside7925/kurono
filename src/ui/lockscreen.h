#pragma once
#include "../kernel/types.h"

class LockScreen {
public:
    static void Show();   // blocks until login succeeds
    enum State {
        // Login flow
        IDLE,            // big clock, tap-to-login
        FADE_IN,         // login UI fading up
        LOGIN,           // username/password entry
        SHAKE,           // wrong password animation
        FADE_OUT,        // success transition
        // Registration wizard
        WIZ_PROFILE,     // step 1
        WIZ_SECURITY,    // step 2
        WIZ_PREFS,       // step 3
        WIZ_SUMMARY,     // step 4
        VERIFY           // checking the password (the spinner frame)
    };
    static State current_state;
    // gfx oracle: draw the idle or login screen into the current back buffer,
    // one deterministic frame (state 0 = idle, 1 = login with dots). no input,
    // no state machine, no present.
    static void PaintForTest(int state);
    // the entry into the desktop after a sign-in: the desktop rises out of the
    // lock screen's background. the gui loop (and the shell pump) call
    // EntryComposite after the desktop is drawn and before the cursor; while
    // EntryActive the frame must be a whole-scene render.
    static bool EntryActive();
    static bool IsUp();
    static const char* Behind();      // the user whose session waits behind it, "" at a first sign-in
    static void EntryComposite();
};
