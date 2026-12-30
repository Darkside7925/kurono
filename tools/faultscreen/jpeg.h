#pragma once
#include <stdint.h>
// a small reader for baseline jpeg: one channel, or three as 4:2:0. whole numbers only, same
// result as libjpeg's normal path to the last bit. every read is bounded.
struct FsJpeg {
    struct Huff { uint16_t fast[512]; int32_t max[18], delta[17]; uint8_t val[256]; bool ok; };
    Huff     dc[2], ac[2];
    uint16_t q[4][64];
};
// bytes of room for the planes, 0 = not a jpeg this can read. sets size and channels.
uint32_t fs_jpeg_room(const uint8_t* d, uint32_t len, uint32_t* w, uint32_t* h, uint32_t* channels);
// out: w * h * channels bytes, red first
bool fs_jpeg(FsJpeg* j, const uint8_t* d, uint32_t len, uint8_t* room, uint8_t* out);
