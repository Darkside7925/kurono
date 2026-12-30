#pragma once
#include "../kernel/types.h"

//  themed window frames: title variants (left, centre, tab, side rail), control
//  glyphs, focus marks and depth styles. every function here is for Theme::Active()
//  only; the old look stays in window_manager.cpp.

struct Window;

namespace ThemeWin {

int  Top();                 // titlebar height above the content (0 for a rail)
int  Left();                // rail width left of the content
int  Radius();
// shadow, body, titlebar and focus mark. the caller draws the content.
void Draw(Window* win, bool with_shadow);
void Shadow(Window* win);   // the depth shadow only, for a pass that reaches only it
void Lift(Window* win, float k);    // how this theme raises a window that is about to snap, k 0..1
bool MovingShadow(const Window* win, float x, float y, float w, float h, float alpha);
uint32_t AppColor(const Window* win);   // the app's own colour in this theme
void SaveCorners(const Window* win);
void RestoreCorners(const Window* win);
int  ButtonAt(const Window* win, int mx, int my);   // 0 close, 1 min, 2 max, -1
bool InTitle(const Window* win, int px, int py);    // drag / context menu zone
bool Hit(const Window* win, int px, int py);        // false in the empty strip beside a tab
int  TabWidth(const Window* win);                   // 0 unless the title is a tab
void Cluster(const Window* win, int* x, int* y, int* w, int* h);   // the buttons' box
// a capture of a tab window: the strip beside the tab is not part of the window
void MaskCapture(const Window* win, unsigned int* px, int w, int h, int r0, int r1);

}
