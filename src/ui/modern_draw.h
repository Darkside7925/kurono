#pragma once
#include "../kernel/types.h"

// anti-aliased drawing for the modern style: rounded rectangles, soft shadows,
// circles and gradient tiles. it draws straight to the frame and is meant for shell
// chrome, not window content.

namespace MDraw {

// rounded rect filled with a vertical gradient (top -> bottom), blended at
// alpha 0..255 over what is already there.
void RoundRect(int x, int y, int w, int h, int r, uint32_t top, uint32_t bottom, int alpha);

static inline void RoundRect(int x, int y, int w, int h, int r, uint32_t c, int alpha) {
    RoundRect(x, y, w, h, r, c, c, alpha);
}

// the same in one solid colour, except for the inside hx0,hy0 - hx1,hy1 that something else
// covers in the same pass.
void RoundRectAround(int x, int y, int w, int h, int r, uint32_t c, int hx0, int hy0, int hx1, int hy1);

// a one-pixel rounded outline, blended at alpha.
void RoundOutline(int x, int y, int w, int h, int r, uint32_t c, int alpha);

// soft drop shadow for a rounded rect: layered falloff `spread` px wide,
// offset down by dy, darkest at `alpha`.
void Shadow(int x, int y, int w, int h, int r, int spread, int dy, int alpha);

void Circle(int cx, int cy, int radius, uint32_t c, int alpha);

// opaque mix of a and b, t 0..255 (0 = a).
uint32_t Mix(uint32_t a, uint32_t b, int t);

// a modern app tile: gradient squircle, top sheen, hairline edge, soft shadow,
// with the AppIcons glyph on top. `size` is the tile side.
void AppTile(int id, int x, int y, int size);

// the tile's base colour (for colour handoffs such as the window open motion).
uint32_t AppTileColor(int id);

// everything here is clipped by the damage scissor only, a PushClipRect does not reach it. this
// narrows the scissor to a rect while it lives.
struct Within {
    int x, y, w, h;
    bool had;
    Within(int rx, int ry, int rw, int rh);
    ~Within();
};

// shared shell surfaces
// one look for every popup in the shell (desktop menu, window menu, toasts),
// matching the settings app: light or dark from ui.appearance, glass panel,
// soft shadow, hairline edge, accent hover pill.
struct Palette {
    uint32_t panel, panel2, line, text, text2, hover, danger, accent;
    bool dark;
};
const Palette& Pal();          // refreshed at most once per 250 ms

// a context menu. items: "-" is a separator, a leading '!' marks a
// destructive row (red), a leading '~' a disabled one. rows start at y + top
// and are item_h tall (the caller keeps its own hit test). hover is the row
// under the pointer or -1. t: 0..1 open progress (scale + fade in).
void Menu(int x, int y, int w, int top, int item_h, const char* const* items, int n, int hover, float t);

// a notification card at (x, y), w x h. kind: 0 info, 1 success, 2 warning,
// 3 error. alpha 0..255.
void Toast(int x, int y, int w, int h, int kind, const char* title, const char* body, int alpha);

}
