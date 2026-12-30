// kui_rec.h: draw only what changed, for ring-3 kui apps.
// an app keeps drawing its whole window every frame, but the calls are written down instead of painted. the list is
// compared with the last frame's: a scrolled part is moved as finished pixels, and only the places where the two
// lists differ are painted again, from the list. the picture is the same as a full redraw, byte for byte
// (kurono.kui.reccheck=1 proves it on every frame). kurono.kui.diff=0 paints the whole window as before.
#pragma once
#include <stdint.h>
#include "../kui_raster.h"

namespace kui {
namespace rec {

struct Box { int x0, y0, x1, y1; };
struct Move { Box b; int dy; };              // the pixels inside b go up by dy (down when negative)
const int MAX_BOX = 16, MAX_LAYER = 4;
struct Plan { Box box[MAX_BOX]; int n; Move mv[MAX_LAYER]; int nm; bool full; };

extern bool g_on;                            // calls are being written down
static inline bool On() { return g_on; }
Box ClipNow();                               // what is not cut away at this point of the list

void Begin(raster::Target& t, int w, int h); // from here on nothing is painted
void End(Plan& p, bool full);                // compare; full = there is no last frame to build on
void Paint(raster::Target& t, const Box& b); // paint one box from the list
int Damage(const Plan& p, Box out[4]);       // what to tell the compositor: at most four boxes over everything touched
bool Check(const uint32_t* px, int pitch, int w, int h);
int  Ops();

// a part of the window whose content scrolls: what is drawn until LayerEnd belongs to it, and oy is where its
// first line is now. the app draws a flat colour under it.
void Layer(int id, int x, int y, int w, int h, int oy);
void LayerEnd();
void PushClip(int x, int y, int w, int h);
void PopClip();

// an app's own painter as one call: i[0..3] is its box (x, y, w, h), my / mf mark the fields that are heights on the
// screen, p points at n bytes that are copied
// a picture a call paints: small ones are copied into the list, a big one is kept as a pointer with a checksum of its
// pixels and must live until the frame is out
struct Pic {
    const void* p; uint32_t n; int stride, kind, h0, h1; const uint32_t* big;
    Pic(const uint32_t* src, int w, int h, int stride);
    static const uint32_t* Get(const void* p, int kind) { return kind ? *(const uint32_t* const*)p : (const uint32_t*)p; }
};
typedef void (*PaintFn)(raster::Target& t, const int* i, const float* f, const void* p);
void Custom(PaintFn fn, const Box& b, const int* i, int ni, unsigned my, const float* f, int nf, unsigned mf,
            const void* p, uint32_t n, bool flat = false);

}  // namespace rec
}  // namespace kui
