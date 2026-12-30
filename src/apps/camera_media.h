// camera_media.h: pixel conversion, jpeg writing and the .kvid recorder for the camera app
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace CamMedia {

struct Buf { uint8_t* p; size_t n, cap; bool failed; };
void Free(Buf& b);

// yuyv (bt.601 limited range) to 0xffrrggbb
void YuyvToArgb(const uint8_t* src, int stride, int w, int h, uint32_t* dst);
// baseline 4:2:2 jpeg from a yuyv frame, w must be even. false when out of memory
bool YuyvToJpeg(const uint8_t* src, int stride, int w, int h, int quality, Buf& out);
// copy a camera mjpeg frame, adding the standard huffman tables most cameras leave out.
// false when it is not a jpeg with a scan
bool MjpegToJpeg(const uint8_t* src, size_t n, Buf& out);

// writes <path>.part and renames it to <path> when finished
struct KvidWriter {
    int      fd;
    void*    index;
    uint32_t count, cap;
    uint64_t pos, first_ms, last_ms;
    int      w, h;
    char     path[256];
};
void Init(KvidWriter& k);
bool KvidOpen(KvidWriter& k, const char* path, int w, int h);
bool KvidAdd(KvidWriter& k, const uint8_t* jpeg, size_t n, uint64_t now_ms);
bool KvidClose(KvidWriter& k);       // false: nothing usable was saved

bool WriteAll(int fd, const void* p, size_t n);
// write a whole file, removing it again when the disk or memory runs out
bool SaveFile(const char* path, const void* p, size_t n);

}  // namespace CamMedia
