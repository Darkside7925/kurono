#pragma once
//  the emoji picker (super+.): a small panel where the pointer is, search by name, recently used
//  first, arrows / enter / mouse; the choice is pasted into the window
//  that had the focus (the clipboard keeps its content). like the search panel, the input thread only queues keys and the desktop
//  frame does the rest. nothing is loaded until it is first opened.

namespace EmojiPicker {
void Request();                 // open or close (any thread)
bool IsOpen();
int  WindowId();                // the dock leaves the panel out
// every key edge while open; true = swallowed
bool KeyEvent(int key, bool pressed, bool shift, bool ctrl, bool alt);
void Pump();                    // once per desktop frame
}
