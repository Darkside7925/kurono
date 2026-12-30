// camera_capture.cpp: v4l2 capture, linux abi only, so it runs unchanged on linux
#include "camera_capture.h"
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/videodev2.h>

namespace Cam {

static int xioctl(int fd, unsigned long req, void* arg) {
    int r;
    do { r = ioctl(fd, req, arg); } while (r < 0 && errno == EINTR);
    return r;
}

static Err fail(Device& d, int e) {
    d.sys_errno = e;
    switch (e) {
        case EACCES: case EPERM:              return DENIED;
        case EBUSY:                           return BUSY;
        case ENOENT: case ENODEV: case ENXIO: return NODEV;
        default:                              return IO;
    }
}

void Init(Device& d) {
    memset(&d, 0, sizeof(d));
    d.fd = -1;
}

bool IsMjpeg(const Device& d) {
    return d.fourcc == V4L2_PIX_FMT_MJPEG || d.fourcc == V4L2_PIX_FMT_JPEG;
}

static Err setup(Device& d, int want_w, int want_h) {
    v4l2_capability cap;
    memset(&cap, 0, sizeof(cap));
    if (xioctl(d.fd, VIDIOC_QUERYCAP, &cap) < 0) return errno == ENOTTY ? NOT_CAPTURE : fail(d, errno);
    uint32_t caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS) ? cap.device_caps : cap.capabilities;
    memcpy(d.card, cap.card, sizeof(d.card) - 1);
    if (!(caps & V4L2_CAP_VIDEO_CAPTURE) || !(caps & V4L2_CAP_STREAMING)) return NOT_CAPTURE;

    // mjpeg first: usb cameras only reach full rate at 720p with it
    uint32_t mjpeg = 0;
    bool yuyv = false;
    for (uint32_t i = 0; i < 64; i++) {
        v4l2_fmtdesc fd;
        memset(&fd, 0, sizeof(fd));
        fd.index = i;
        fd.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        if (xioctl(d.fd, VIDIOC_ENUM_FMT, &fd) < 0) break;
        if (fd.pixelformat == V4L2_PIX_FMT_MJPEG || fd.pixelformat == V4L2_PIX_FMT_JPEG) mjpeg = fd.pixelformat;
        if (fd.pixelformat == V4L2_PIX_FMT_YUYV) yuyv = true;
    }
    if (!mjpeg && !yuyv) return NO_FORMAT;

    v4l2_format f;
    memset(&f, 0, sizeof(f));
    f.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    f.fmt.pix.width = (uint32_t)want_w;
    f.fmt.pix.height = (uint32_t)want_h;
    f.fmt.pix.pixelformat = mjpeg ? mjpeg : V4L2_PIX_FMT_YUYV;
    f.fmt.pix.field = V4L2_FIELD_ANY;
    if (xioctl(d.fd, VIDIOC_S_FMT, &f) < 0) return fail(d, errno);
    d.fourcc = f.fmt.pix.pixelformat;
    if (!IsMjpeg(d) && d.fourcc != V4L2_PIX_FMT_YUYV) return NO_FORMAT;
    d.w = (int)f.fmt.pix.width;
    d.h = (int)f.fmt.pix.height;
    if (d.w < 2 || d.h < 1 || d.w > 4096 || d.h > 4096) return NO_FORMAT;
    d.stride = (int)f.fmt.pix.bytesperline;
    if (!IsMjpeg(d) && d.stride < d.w * 2) d.stride = d.w * 2;

    v4l2_requestbuffers rb;
    memset(&rb, 0, sizeof(rb));
    rb.count = 4;
    rb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    rb.memory = V4L2_MEMORY_MMAP;
    if (xioctl(d.fd, VIDIOC_REQBUFS, &rb) < 0) return fail(d, errno);
    if (rb.count < 1) return fail(d, ENOMEM);
    int n = rb.count > 8 ? 8 : (int)rb.count;
    for (int i = 0; i < n; i++) {
        v4l2_buffer b;
        memset(&b, 0, sizeof(b));
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        b.memory = V4L2_MEMORY_MMAP;
        b.index = (uint32_t)i;
        if (xioctl(d.fd, VIDIOC_QUERYBUF, &b) < 0) return fail(d, errno);
        void* m = mmap(nullptr, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, d.fd, b.m.offset);
        if (m == MAP_FAILED) return fail(d, errno);
        d.map[i] = m;
        d.len[i] = b.length;
        d.nbuf = i + 1;
    }
    return OK;
}

Err Open(Device& d, const char* path, int want_w, int want_h) {
    Init(d);
    // blocking open: the permission question is answered inside it
    do { d.fd = open(path, O_RDWR | O_CLOEXEC); } while (d.fd < 0 && errno == EINTR);
    if (d.fd < 0) return fail(d, errno);
    int fl = fcntl(d.fd, F_GETFL);
    if (fl >= 0) fcntl(d.fd, F_SETFL, fl | O_NONBLOCK);
    Err e = setup(d, want_w, want_h);
    if (e != OK) {
        int se = d.sys_errno;
        Close(d);
        d.sys_errno = se;
    }
    return e;
}

Err Start(Device& d) {
    for (int i = 0; i < d.nbuf; i++) {
        Frame f = { i, nullptr, 0, false };
        Err e = OK;
        if (!Requeue(d, f, &e)) return e;
    }
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(d.fd, VIDIOC_STREAMON, &type) < 0) return fail(d, errno);
    d.streaming = true;
    return OK;
}

int Dequeue(Device& d, Frame& f, Err* err) {
    v4l2_buffer b;
    memset(&b, 0, sizeof(b));
    b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    b.memory = V4L2_MEMORY_MMAP;
    if (xioctl(d.fd, VIDIOC_DQBUF, &b) < 0) {
        if (errno == EAGAIN) return 0;
        *err = fail(d, errno);
        return -1;
    }
    if ((int)b.index >= d.nbuf) { *err = fail(d, EIO); return -1; }
    f.index = (int)b.index;
    f.data = (const uint8_t*)d.map[b.index];
    f.size = b.bytesused <= d.len[b.index] ? b.bytesused : d.len[b.index];
    f.bad = (b.flags & V4L2_BUF_FLAG_ERROR) != 0 || f.size == 0;
    // a short raw frame would be read past its end
    if (!IsMjpeg(d) && f.size < (size_t)d.stride * (size_t)(d.h - 1) + (size_t)d.w * 2) f.bad = true;
    return 1;
}

bool Requeue(Device& d, const Frame& f, Err* err) {
    v4l2_buffer b;
    memset(&b, 0, sizeof(b));
    b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    b.memory = V4L2_MEMORY_MMAP;
    b.index = (uint32_t)f.index;
    if (xioctl(d.fd, VIDIOC_QBUF, &b) < 0) { *err = fail(d, errno); return false; }
    return true;
}

void Close(Device& d) {
    if (d.fd >= 0 && d.streaming) {
        int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        xioctl(d.fd, VIDIOC_STREAMOFF, &type);
    }
    for (int i = 0; i < d.nbuf; i++) if (d.map[i]) munmap(d.map[i], d.len[i]);
    if (d.fd >= 0) {
        if (d.nbuf) {
            v4l2_requestbuffers rb;
            memset(&rb, 0, sizeof(rb));
            rb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            rb.memory = V4L2_MEMORY_MMAP;
            xioctl(d.fd, VIDIOC_REQBUFS, &rb);
        }
        close(d.fd);
    }
    int se = d.sys_errno;
    Init(d);
    d.sys_errno = se;
}

const char* ErrTitle(Err e) {
    switch (e) {
        case DENIED:      return "Camera access was denied";
        case BUSY:        return "The camera is in use";
        case NODEV:       return "No camera found";
        case NOT_CAPTURE: return "This is not a camera";
        case NO_FORMAT:   return "Picture format not supported";
        default:          return "The camera stopped working";
    }
}

const char* ErrText(Err e) {
    switch (e) {
        case DENIED:      return "Camera was not allowed to use it. Try again to be asked once more.";
        case BUSY:        return "Another app is using it. Close that app, then try again.";
        case NODEV:       return "Connect a camera. This window will pick it up.";
        case NOT_CAPTURE: return "This video device cannot take pictures.";
        case NO_FORMAT:   return "It offers neither MJPEG nor YUYV pictures.";
        default:          return "The driver reported an error.";
    }
}

}  // namespace Cam
