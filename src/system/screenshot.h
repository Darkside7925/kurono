#pragma once
#include "../kernel/types.h"

// screenshot - snapshot the active framebuffer into a 32bpp uncompressed
// bottom-up BMP and persist it through the kvfs. heap-backed, freed after
// the write.

class Screenshot {
public:
    // capture the current back buffer to a BMP at the given kvfs path.
    // returns true on success (buffer allocated, encoded, written).
    static bool CaptureToBMP(const char* kvfs_path);

    // capture to a unique path "/home/user/screenshot_<ms>.bmp" derived
    // from the real-time clock for uniqueness.
    static bool CaptureTimestamped();

    // downscaled capture (longest side <= max_dim) into a BMP at the given
    // path. used by the screen recorder so a frame sequence stays small.
    static bool CaptureScaledToBMP(const char* kvfs_path, int max_dim);

    // png of a screen rectangle (clipped to the screen) at the given path.
    static bool CaptureRegionPNG(const char* kvfs_path, int x, int y, int w, int h);
    // the two halves of it: copy the pixels now, pack and write them anywhere.
    // SavePNG frees g->px.
    struct Grabbed { uint8_t* px; size_t cap; int w, h; uint32_t pitch; int bpp; };   // px: null or a ready buffer
    static bool GrabRegion(int x, int y, int w, int h, Grabbed* g);
    static bool SavePNG(const char* kvfs_path, Grabbed* g);

    // the print screen key: the whole screen, or only the focused window when
    // window_only, saved as /home/user/Pictures/Screenshot_<date>_<time>.png.
    // out_path (optional) receives the file name.
    static bool CaptureToPictures(bool window_only, char* out_path, int out_cap);

    // the input loop records a key press here; the desktop frame takes it and
    // runs the capture (it owns the back buffer). take returns 0 none, 1 the
    // screen, 2 the focused window.
    static void Request(bool window_only);
    static int  TakeRequest();
};

// end of file.
