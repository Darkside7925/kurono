#pragma once
//  kurono os - workspace overview
//  Super+Tab shows every workspace as a card with its windows laid out in
//  miniature (live thumbnails from the alt-tab cache). click a card to go
//  there, click a window to go there and focus it, drag a window onto another
//  card to move it, Esc closes. the model lives in ui/workspaces.* (the
//  window manager side); this file is only the picture and the pointer.

namespace WsOverview {

// installs the key hook (Super+Tab, then Esc / arrows / Enter / 1-9 while open).
void Init();

bool IsOpen();          // open, or still fading out
void Open();
void Close();
void Toggle();

// the touchpad opens or closes it by hand: 0 closed .. 1 open
bool SwipeBegin(bool opening);
void SwipeTo(float t);
void SwipeEnd(bool open);

// the desktop frame calls this first in HandleInput. while the overview is up
// it owns the pointer and the keyboard: returns true when the frame's input
// was swallowed (the caller returns at once).
bool HandleInput(int mx, int my, bool mouse_down, bool clicked, char key);

// draws the dim and the cards. called after the windows, before the menu bar
// and dock, so those stay on top.
void Render();

bool Animating();       // a fade or a spring is in flight (keep frames coming)

// a menu bar dot was clicked etc. never needs this; kept for the boot self
// test (kurono.wstest=overview): open it without a key press.
void OpenForTest();

}  // namespace WsOverview
