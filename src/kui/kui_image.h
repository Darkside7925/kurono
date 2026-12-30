// kui_image.h: images for kui apps: decode, resize, colour, disk cache API note (namespace kui::img).
// Pixels are 0xaarrggbb straight alpha, row-major, no padding (stride == w). struct Image { int w, h;
// uint32_t* px; } px is owned by the caller: release with Free(&img). bool Decode(data, n, &img,
// &limits) PNG or JPEG (sniffed, never trusted by extension).
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace kui {
namespace img {

struct Image { int w, h; uint32_t* px; };

struct Limits {
    size_t max_bytes;
    int    max_side;
    int    max_pixels;
};
extern const Limits kDefaultLimits;       // 16 MiB, 8192, 16 Mpx

void Free(Image* im);                                         // frees px, zeroes the struct
bool Alloc(Image* im, int w, int h);                          // zeroed, checks the same caps as Decode

bool Sniff(const void* data, size_t n, int* w, int* h, const Limits* lim = nullptr);
bool Decode(const void* data, size_t n, Image* out, const Limits* lim = nullptr);
bool LoadFile(const char* path, Image* out, const Limits* lim = nullptr);
bool Resize(const Image& src, int w, int h, Image* out);
uint32_t AverageColor(const Image& im);
uint32_t DominantColor(const Image& im);
uint32_t WashColor(uint32_t c, bool dark);

bool   CacheOpen(const char* dir, size_t max_bytes);
bool   CachePut(const char* key, const void* data, size_t n);
bool   CacheGet(const char* key, Image* out, const Limits* lim = nullptr);
bool   CacheHas(const char* key);
void   CacheRemove(const char* key);
void   CacheClear();
size_t CacheBytes();

int Selftest(const void* png, size_t pn, const void* jpg, size_t jn, char* report, int cap);

}  // namespace img
}  // namespace kui
// end
