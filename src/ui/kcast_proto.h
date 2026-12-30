// kcast_proto.h: screen sharing between the kernel (src/ui/kcast.cpp) and the ring-3 service kcastd.
// one device, /dev/kcast. only /usr/bin/kcastd (the kernel's own copy) may open it. the kernel shows the
// picker, decides, draws the "sharing" mark and hands out pictures; kcastd only speaks d-bus and pipewire.
#pragma once
#include <stdint.h>
#define KCAST_VERSION 1u
enum { KCAST_SCREEN = 1, KCAST_WINDOW = 2 };                       // kinds, a mask in ask.kinds
enum { KCAST_CURSOR_HIDDEN = 1, KCAST_CURSOR_IN_PICTURE = 2 };
struct KcastAsk {            // ioctl KCAST_IOC_ASK, returns a request id > 0 or -errno
    uint32_t version, app_pid;   // the pid behind the d-bus sender; the kernel looks up the real name itself
    uint32_t kinds, cursor;
    uint32_t multiple;           // 0 today
    uint32_t pad[3];
};
struct KcastEvent {          // read() gives whole events; poll() says when. never blocks with O_NONBLOCK
    uint32_t type, id;           // id: the request, later the stream (same number)
    int32_t  status;             // ANSWER: 0 granted, 1 the person said no, 2 timed out or closed
    uint32_t kind, w, h, stride; // ANSWER, SIZE. format is always BGRx, 4 bytes
    uint32_t pad;
};
enum { KCAST_EV_ANSWER = 1, KCAST_EV_FRAME = 2, KCAST_EV_SIZE = 3, KCAST_EV_ENDED = 4 };   // ENDED: stopped by the person, window closed, screen locked
struct KcastStart { uint32_t id, max_fps; };   // KCAST_IOC_START: pictures flow only after this. KCAST_IOC_STOP takes the id
#define KCAST_SLOTS 4u
#define KCAST_MAX_RECTS 16u
struct KcastRing {           // mmap(/dev/kcast, offset = id << 32), read only for kcastd except `reading`
    uint32_t version, slots, w, h, stride, slot_bytes, first_slot_off, gen;   // gen changes with SIZE: map again
    uint32_t newest;             // slot index, written last, release order
    uint32_t reading;            // slot kcastd copies from right now (or ~0): the kernel never writes that one
    struct { uint64_t seq, t_ns; uint32_t nrects, pad; struct { uint32_t x, y, w, h; } rect[KCAST_MAX_RECTS]; } slot[KCAST_SLOTS];
};
#define KCAST_IOC_ASK   0x4B430001u
#define KCAST_IOC_START 0x4B430002u
#define KCAST_IOC_STOP  0x4B430003u
// a second handle for ONE granted stream, made to be passed on to the program that asked (SCM_RIGHTS, d-bus). it can
// only START, STOP, read events of, poll and map that one stream, never ask. takes the id, returns the fd. closing the
// last handle ends the stream.
#define KCAST_IOC_HANDLE 0x4B430004u
