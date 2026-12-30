#pragma once
// kurono os - clipboard history (super+v), next to the emoji picker the things copied recently, newest
// first, as text or pictures. typing searches the list. arrows and enter, or a click, paste into the
// window that had focus. delete removes one entry, ctrl+p pins one, and "clear all" keeps only the
// pinned entries. the list lives in kernel memory only (ui.conf clipboard.history, default on).

namespace ClipboardUI {
void Tick();   // once per desktop frame: the panel, a paste on its way, the setting
    void Request();                                 // super+v: open or close (any thread)
    bool IsOpen();
    int  WindowId();                                // the dock leaves the panel out
    // every key edge while the panel is open; true = swallowed
    bool KeyEvent(int key, bool pressed, bool shift, bool ctrl, bool alt);
    // paste the clipboard into window `wid` as soon as it has the focus again
    void PasteInto(int wid);
    // the same with a text that is only lent: the clipboard keeps what it had (the emoji picker)
    void InsertInto(int wid, const char* text);
    void Disable();                                 // kurono.cliphist=0
    bool Work();                                    // on the worker: one thumbnail; true if it did one
}

// end of file.
