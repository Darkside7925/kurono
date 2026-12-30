#pragma once
//  kurono os - universal search panel (super+space, and the menu bar button)
//
//  a centred frameless window in the modern look: a search box and the
//  results of SearchIndex::Query grouped as Answer / Apps / Settings / Files.
//  the keyboard is first (arrows, enter, ctrl+enter, tab, esc); the mouse works
//  too. all state lives on the desktop frame: the input thread only queues key
//  edges, Pump() (called once per desktop frame) does the rest, so no window is
//  ever created or launched from the input thread.

namespace SearchPanel {
    void Request();                 // open or close (any thread: sets a flag for Pump)
    bool IsOpen();                  // open, or an open request not yet served
    // every key edge while the panel is open. returns true when it swallowed the
    // event (always, while open: the panel is modal). input thread.
    bool KeyEvent(int key, bool pressed, bool shift, bool ctrl, bool alt);
    // the desktop frame: serves the open/close request, drains queued keys, runs
    // the query, launches a chosen result.
    void Pump();
    void Close();
    // kernel build, once at boot: the main switches of the Settings pages, so a query like "dark" or
    // "mute" lands on the right page (the pages themselves are registered by SystemSettings).
    void RegisterSettingItems();
    // a magnifier at (x, y), size s: ring in color, its inside filled with inner.
    void DrawGlyph(int x, int y, int s, unsigned int color, unsigned int inner);
}

// numbers the Settings > Search page shows. kernel build: SearchIndex directly
// (search_panel.cpp). ring-3 Settings: the search.* info keys (kui_r3_settings.cpp).
namespace SearchStats {
    bool Enabled();
    bool Ready();
    int  Files();
    int  Bytes();
    int  Recents();
    void ClearRecents();
}

// end
