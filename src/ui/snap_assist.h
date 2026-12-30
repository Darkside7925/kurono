#pragma once
#include "../kernel/types.h"
#include "../drivers/graphics.h"

//  window snapping as the person sees it: the glass panel behind a dragged window, the
//  strip of layouts at the top, the lift of the window in hand, and the offer to fill the
//  rest after a drop. the window manager owns the windows and the zones; this file owns
//  what moves and what is drawn. kurono.wm.snapanim=0 is the old tint.

struct Window;

namespace SnapAssist {

struct Area { int x, y, w, h; };

// a title drag moved, or just started
void Drag(Window* win, int mx, int my);
// the button went up. the zone and its work area when the window was let go on one, else -1
int  Release(Window* win, int mx, int my, Area* area);
// the window took its zone: the panel waits for it there
void Land(Window* win);
void Cancel();

// once per frame, before the frame's damage is collected
void Frame();
bool Moving();                 // a spring is on its way
bool Live();                   // anything of it is on screen
bool Over(int x0, int y0, int x1, int y1);   // the strip or the offer lies over this box

void Moved(int ox, int oy, int w, int h, int dx, int dy);   // the window in hand went as a block of pixels
bool HoldsCopy();              // no moving by blocks now

// the painters. the window loop calls the first right before the window it belongs to, inside its clip
bool Under(int win_id);
void PaintUnder(Window* win);
void PaintOver();

// the offer takes the pointer while it is over the panel, and escape
bool HandleInput(int mx, int my, bool down, bool clicked, char key);
void DropOffer();
bool Takes(int px, int py);   // the offer is what lies under this point

}
