#pragma once
// kurono os, browser stub.
//
// No bare-metal c++ browser on github fits, since netsurf, dillo and ladybird all need libc, posix
// or x11. This file only shows a notice that the browser was removed.
#include "../ui/window_manager.h"
#include "../kernel/types.h"

class KBrowse {
public:
    static void Open();
    static void Open(const char* url);
    static void Close();
    static bool IsOpen();
    static void OnRender(Window* w);
    static void OnInput(Window* w, int event, int a, int b);
    static int win_id;
};
typedef KBrowse BrowserApp;
