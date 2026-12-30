// kcast.h: kernel side of screen sharing. the device protocol is in kcast_proto.h.
#pragma once
#include "../kernel/types.h"
#include "kcast_proto.h"

struct LinuxProcess;
struct LinuxFd;
struct Window;

namespace KCast {

struct Rect { int x, y, w, h; };

// a picker source: a screen or one window's own content.
struct Source {
    uint32_t kind;              // KCAST_SCREEN or KCAST_WINDOW
    int      window_id;         // 0 for a screen
    char     title[64];
    char     app[64];
    int      x, y, w, h;        // screen rect, or content rect for a window
};

struct Request {
    uint32_t id;
    uint32_t app_pid;
    char     app[64];           // looked up by the kernel from app_pid
    uint32_t kinds;
    uint32_t cursor;
};

// answer: status 0 granted, 1 the person said no, 2 timed out or closed.
// src is the chosen source when status is 0, else null.
typedef void (*AnswerFn)(void* user, uint32_t id, int status, const Source* src);

// the ask window. the kernel only calls Open and Close, and draws or reads the list
// through SourceCount, SourceAt and Thumbnail while it is open.
namespace Picker {
void Open(const Request& req, AnswerFn cb, void* user);
bool Active();
void Close(int status);         // 1 no, 2 timeout or closed
int  SourceCount();
bool SourceAt(int i, Source* out);
const uint32_t* Thumbnail(int i, int* w, int* h, int* stride);
}

// /dev/kcast.
int      OpenFile(LinuxProcess* p);
void     Retain(const LinuxFd* f);
void     Close(const LinuxFd* f);
int32_t  Ioctl(LinuxProcess* p, LinuxFd* f, uint32_t cmd, uint64_t arg);
int32_t  Read(LinuxProcess* p, LinuxFd* f, uint64_t ubuf, uint64_t count);
bool     ReadReady(uint32_t slot);
uint32_t Readiness(const LinuxFd* f);
int64_t  Mmap(LinuxProcess* p, LinuxFd* f, uint64_t addr, uint64_t len,
              uint32_t prot, uint32_t flags, uint64_t offset);

// compositor hooks.
void Tick();
void OnPresent(const Rect* rects, int count, bool full);
void WaitFrameRead();
void RenderOverlay();
// the red frame of a shared window, right after the window itself: what covers the window covers the frame
void AfterWindow(int win_id);
bool PickerActive();
bool SharingActive();
bool HandlePointer(int mx, int my, bool down, bool clicked);
bool HandleKey(int key, bool pressed);
void OnScreenLocked();

// privacy: private windows and kernel-drawn password fields.
void SetWindowPrivate(int win_id, bool on);
bool IsWindowPrivate(int win_id);
void BeginWindowMask(int win_id);                  // a window's content is about to render
void AddSensitiveRect(int x, int y, int w, int h); // screen coords of a kernel-drawn password field
void TestWindowHook(int win_id, int x, int y, int w, int h);  // test-only mask rect (kurono.kcasttest.pass=1)

// idle cpu help for the large copy.
bool ApJobPending();
void ApJobService();

constexpr uint32_t MASK_COLOR = 0xFF202020u;       // flat area used instead of private content
constexpr uint32_t PICKER_TIMEOUT_MS = 120000u;
constexpr int THUMB_MAX_W = 480;

}  // namespace KCast
