// camera_capture.h: single planar mmap capture through the standard v4l2 ioctls
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace Cam {

enum Err { OK = 0, DENIED, BUSY, NODEV, NOT_CAPTURE, NO_FORMAT, IO };

struct Device {
    int      fd;
    uint32_t fourcc;                 // V4L2_PIX_FMT_MJPEG or V4L2_PIX_FMT_YUYV
    int      w, h, stride;
    void*    map[8];
    size_t   len[8];
    int      nbuf;
    bool     streaming;
    char     card[32];
    int      sys_errno;              // of the call that failed
};

struct Frame { int index; const uint8_t* data; size_t size; bool bad; };

void Init(Device& d);
bool IsMjpeg(const Device& d);
// open() may block while the kernel asks the user, so call this off the ui thread
Err  Open(Device& d, const char* path, int want_w, int want_h);
Err  Start(Device& d);
// 1 frame, 0 nothing yet, -1 failed (err set). poll d.fd for POLLIN first
int  Dequeue(Device& d, Frame& f, Err* err);
bool Requeue(Device& d, const Frame& f, Err* err);
void Close(Device& d);

const char* ErrTitle(Err e);
const char* ErrText(Err e);

}  // namespace Cam
