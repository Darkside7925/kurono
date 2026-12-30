#pragma once
#include "../kernel/types.h"

// magnifier lens frame - the look of the lens border and shadow. the magnifier
// present calls this right after compositing the zoomed lens content, so the
// frame is drawn unscaled into the FINAL picture. the zoomed content leaves the
// rounded corners empty, and the drop shadow blends over what is under it, so
// the handler also gets the composed (unzoomed) back buffer as the source of
// truth. (sn owns the look; the signature is the pair contract, PAIR_NOTES.md)

namespace MagLens {

int Radius();   // corner radius in px (sn chooses)
int Margin();   // px around the lens rect DrawFrame may modify (shadow extent)

// dst/pitch:   the final 32bpp output picture (pitch in bytes)
// src/spitch:  the composed UNZOOMED back buffer, same size as dst
// x,y,w,h:     the lens rect in screen coords; dw,dh: size of both buffers
// draws, bounds-clipped to rect +/- Margin(): the shadow blended from src
// outside the rounded rect, the four corner areas restored from src, the 2px
// border + inner hairline. never writes outside rect +/- Margin().
// tone: optional per-pixel colour filter / night light, applied to every pixel
// taken from src (the zoomed picture was toned by the present already).
void DrawFrame(uint8_t* dst, uint32_t pitch, const uint8_t* src, uint32_t spitch,
               int dw, int dh, int x, int y, int w, int h, bool invert,
               uint32_t (*tone)(uint32_t c) = nullptr);

}  // namespace MagLens

// end
