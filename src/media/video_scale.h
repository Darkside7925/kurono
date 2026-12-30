// this is the bilinear row scaler, pure integer code. it computes each column's
// position and weight once per size.
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace VideoScale {

// one entry per output column: (source x << 8) | 8-bit weight of the right-hand tap.
inline void BuildXMap(uint32_t* xm, int src_w, int sw) {
    uint32_t step = ((uint32_t)src_w << 16) / (uint32_t)sw;
    uint32_t xq = 0;
    for (int i = 0; i < sw; i++) {
        uint32_t sx = xq >> 16;
        uint32_t fx = (xq >> 8) & 0xFFu;
        if (sx >= (uint32_t)src_w) { sx = (uint32_t)src_w - 1; fx = 0; }
        xm[i] = (sx << 8) | fx;
        xq += step;
    }
}

// the 8-bit red and blue of a pixel sit in the 0x00FF00FF lanes; a lane times a weight <= 256 stays
// under 65536, so two channels go through one 32-bit multiply with no carry between them.
static const uint32_t kLane = 0x00FF00FFu;

// one output row from source rows r0/r1 (rgba bytes, src_w wide) with vertical weight fy (0..255),
// output columns [x0,x1) taken from the map; out[0] is column x0. the source is read as rgba bytes
// (r in the low byte); the result is argb with red in bits 16..23, like the old loop wrote it.
inline void ScaleRow(const uint32_t* xm, int src_w, const uint8_t* r0, const uint8_t* r1, int fy,
                     int x0, int x1, uint32_t* out) {
    const uint32_t* p0 = (const uint32_t*)r0;
    const uint32_t* p1 = (const uint32_t*)r1;
    uint32_t wy1 = (uint32_t)fy, wy0 = 256u - wy1;
    uint32_t last = (uint32_t)src_w - 1;
    for (int i = x0; i < x1; i++) {
        uint32_t m = xm[i];
        uint32_t sx = m >> 8, wx1 = m & 0xFFu, wx0 = 256u - wx1;
        uint32_t sx1 = sx < last ? sx + 1 : sx;
        uint32_t a = p0[sx], b = p0[sx1], c = p1[sx], d = p1[sx1];
        // horizontal, both rows (rb lane then g lane)
        uint32_t t0rb = (((a & kLane) * wx0 + (b & kLane) * wx1) >> 8) & kLane;
        uint32_t t1rb = (((c & kLane) * wx0 + (d & kLane) * wx1) >> 8) & kLane;
        uint32_t t0g  = ((((a >> 8) & 0xFFu) * wx0 + ((b >> 8) & 0xFFu) * wx1) >> 8);
        uint32_t t1g  = ((((c >> 8) & 0xFFu) * wx0 + ((d >> 8) & 0xFFu) * wx1) >> 8);
        // vertical
        uint32_t rb = ((t0rb * wy0 + t1rb * wy1) >> 8) & kLane;
        uint32_t g  = (t0g * wy0 + t1g * wy1) >> 8;
        // swap red and blue: the source keeps red in the low byte, the output wants it in bits 16..23
        rb = ((rb << 16) | (rb >> 16)) & kLane;
        out[i - x0] = 0xFF000000u | rb | (g << 8);
    }
}

// the vertical source pair and weight for output row j of an sh-high fit of a src_h-high image.
inline void RowPos(int j, int sh, int src_h, int* sy, int* sy1, int* fy) {
    uint32_t y_step = ((uint32_t)src_h << 16) / (uint32_t)sh;
    uint32_t yq = (uint32_t)j * y_step;
    int y0 = (int)(yq >> 16);
    int f = (int)((yq >> 8) & 0xFF);
    int y1 = y0 + 1 < src_h ? y0 + 1 : src_h - 1;
    if (y0 >= src_h) { y0 = src_h - 1; y1 = y0; }
    *sy = y0; *sy1 = y1; *fy = f;
}

}  // namespace VideoScale

// end of file.
