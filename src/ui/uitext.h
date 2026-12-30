// the text on the screen, with where each string sits, so a program can inspect the
// desktop without reading pixels. the shell text comes from the font engine and app
// text from the app when switched on. off by default.
#pragma once
#include "../kernel/types.h"

namespace UiText {
    void Enable();                       // from now on apps that start write their text down
    bool Enabled();
    // the list, one thing per line: kind "name" x,y size (x,y = the middle, a place
    // to click). blocks until the desktop has drawn a frame. bytes written
    int  List(char* out, int max);
    void GuiTurn();                      // gui thread, before it draws (Kos::ApplyPendingUi)
}

// end of file.
