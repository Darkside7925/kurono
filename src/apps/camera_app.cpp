// camera_app.cpp: the camera app, ring 3 only. a capture thread owns the device (open() blocks while
// the kernel asks the user), the ui thread draws what it publishes. --selftest runs without a window
#include "camera_capture.h"
#include "camera_media.h"
#include "../kui/kui.h"
#include "../media/kvid.h"
#include "../third_party/stb_image.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/videodev2.h>

#ifndef CAMERA_MAX_DEVS
#define CAMERA_MAX_DEVS 8
#endif

namespace {

enum Phase { P_OPENING, P_LIVE, P_ERROR };

const uint64_t REC_MAX_BYTES  = 256ull * 1024 * 1024;   // /home lives in ram
const uint64_t REC_KEEP_FREE  = 192ull * 1024 * 1024;
const uint64_t REC_FRAME_MS   = 66;                     // at most 15 pictures a second

struct Picture { uint32_t* px; int w, h, cap; };

struct Shared {
    pthread_mutex_t lock;
    Phase    phase;
    Cam::Err err;
    int      dev[CAMERA_MAX_DEVS];       // the /dev/videoN numbers present
    int      ndev, cur;                  // cur = N of the chosen node
    Picture  view;                       // the newest preview picture
    Picture  last;                       // the last photo, or the first picture of the last video
    char     last_path[256];
    bool     last_video;
    bool     recording;
    uint32_t rec_start_ms;
    uint64_t rec_bytes;
    uint32_t frame_ms;                   // when the last frame arrived
    char     toast[128];
    uint32_t toast_ms;
    bool     mirror;
} g = { PTHREAD_MUTEX_INITIALIZER, P_OPENING, Cam::OK, {0}, 0, 0, {0, 0, 0, 0}, {0, 0, 0, 0}, {0}, false, false, 0, 0, 0, {0}, 0, true };

// requests from the ui to the capture thread
int g_want_photo, g_want_rec, g_want_next, g_want_retry, g_quit;
int g_cmd_pipe[2] = { -1, -1 }, g_note_pipe[2] = { -1, -1 };
int g_in_open;
pthread_t g_thread;
bool g_thread_up;

uint32_t ms_now() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
}

void poke(int fd) { if (fd >= 0) { char c = 1; ssize_t r = write(fd, &c, 1); (void)r; } }
void drain(int fd) { char b[64]; while (fd >= 0 && read(fd, b, sizeof(b)) == (ssize_t)sizeof(b)) {} }
void ask(int* flag) { __atomic_store_n(flag, 1, __ATOMIC_RELEASE); poke(g_cmd_pipe[1]); }
bool take(int* flag) { return __atomic_exchange_n(flag, 0, __ATOMIC_ACQ_REL) != 0; }
bool quitting() { return __atomic_load_n(&g_quit, __ATOMIC_ACQUIRE) != 0; }

void toast(const char* text) {
    fprintf(stderr, "[camera] %s\n", text);
    pthread_mutex_lock(&g.lock);
    snprintf(g.toast, sizeof(g.toast), "%s", text);
    g.toast_ms = ms_now();
    pthread_mutex_unlock(&g.lock);
    poke(g_note_pipe[1]);
}

void set_phase(Phase p, Cam::Err e) {
    pthread_mutex_lock(&g.lock);
    g.phase = p;
    g.err = e;
    pthread_mutex_unlock(&g.lock);
    poke(g_note_pipe[1]);
}

// nodes that turned out not to be cameras. capture thread only
bool g_not_camera[CAMERA_MAX_DEVS];

// a usb camera also has a metadata node. sysfs says so without opening it
bool second_node(int i) {
    char p[64], c[8];
    snprintf(p, sizeof(p), "/sys/class/video4linux/video%d/index", i);
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t n = read(fd, c, sizeof(c) - 1);
    close(fd);
    if (n <= 0) return false;
    c[n] = 0;
    return atoi(c) > 0;
}

// stat only: opening a node asks the user for permission
void scan_devices() {
    int found[CAMERA_MAX_DEVS], n = 0;
    for (int i = 0; i < CAMERA_MAX_DEVS; i++) {
        char p[24];
        snprintf(p, sizeof(p), "/dev/video%d", i);
        struct stat st;
        if (stat(p, &st) != 0) { g_not_camera[i] = false; continue; }
        if (!g_not_camera[i] && !second_node(i)) found[n++] = i;
    }
    pthread_mutex_lock(&g.lock);
    bool changed = n != g.ndev || memcmp(found, g.dev, sizeof(int) * (size_t)n) != 0;
    g.ndev = n;
    memcpy(g.dev, found, sizeof(int) * (size_t)n);
    bool have = false;
    for (int i = 0; i < n; i++) have |= found[i] == g.cur;
    if (!have) g.cur = n ? found[0] : 0;
    pthread_mutex_unlock(&g.lock);
    if (changed) poke(g_note_pipe[1]);
}

const char* save_dir() {
    const char* d = getenv("KURONO_CAMERA_DIR");
    return d && d[0] ? d : "/home/user/Pictures";
}

void make_dirs(const char* path) {
    char b[256];
    snprintf(b, sizeof(b), "%s", path);
    for (char* p = b + 1; *p; p++) if (*p == '/') { *p = 0; mkdir(b, 0755); *p = '/'; }
    mkdir(b, 0755);
}

// <dir>/<kind>_YYYY-MM-DD_HH-MM-SS.<ext>, -2, -3 on a clash
void new_name(char* out, size_t cap, const char* kind, const char* ext) {
    make_dirs(save_dir());
    time_t t = time(nullptr);
    struct tm tm;
    localtime_r(&t, &tm);
    char stamp[32];
    strftime(stamp, sizeof(stamp), "%Y-%m-%d_%H-%M-%S", &tm);
    for (int i = 1; i < 100; i++) {
        char suffix[8] = "";
        if (i > 1) snprintf(suffix, sizeof(suffix), "-%d", i);
        snprintf(out, cap, "%s/%s_%s%s.%s", save_dir(), kind, stamp, suffix, ext);
        if (access(out, F_OK) != 0) return;
    }
}

const char* base_name(const char* p) {
    const char* s = strrchr(p, '/');
    return s ? s + 1 : p;
}

bool fit_picture(Picture& p, int w, int h) {
    if (w * h > p.cap) {
        free(p.px);
        p.px = (uint32_t*)malloc((size_t)w * h * 4);
        p.cap = p.px ? w * h : 0;
    }
    p.w = p.px ? w : 0;
    p.h = p.px ? h : 0;
    return p.px != nullptr;
}

// decode one camera frame to argb. jpeg must already carry its tables
bool decode(const Cam::Device& d, const uint8_t* data, const CamMedia::Buf& jpeg, Picture& out) {
    if (!Cam::IsMjpeg(d)) {
        if (!fit_picture(out, d.w, d.h)) return false;
        CamMedia::YuyvToArgb(data, d.stride, d.w, d.h, out.px);
        return true;
    }
    int w = 0, h = 0, comp = 0;
    if (!stbi_info_from_memory(jpeg.p, (int)jpeg.n, &w, &h, &comp) || w < 1 || h < 1 || w > 4096 || h > 4096) return false;
    unsigned char* rgba = stbi_load_from_memory(jpeg.p, (int)jpeg.n, &w, &h, &comp, 4);
    if (!rgba) return false;
    bool ok = fit_picture(out, w, h);
    for (int i = 0; ok && i < w * h; i++) {
        const unsigned char* s = rgba + (size_t)i * 4;
        out.px[i] = 0xFF000000u | ((uint32_t)s[0] << 16) | ((uint32_t)s[1] << 8) | (uint32_t)s[2];
    }
    stbi_image_free(rgba);
    return ok;
}

struct Worker {
    Cam::Device  cam;
    CamMedia::KvidWriter rec;
    CamMedia::Buf jpeg;
    Picture      back;
    uint32_t     rec_last_ms, mem_ms;
    int          dropped;
};

// the jpeg of this frame, encoding it when the camera sends yuyv
bool frame_jpeg(Worker& w, const Cam::Frame& f, int quality) {
    if (Cam::IsMjpeg(w.cam)) return CamMedia::MjpegToJpeg(f.data, f.size, w.jpeg);
    return CamMedia::YuyvToJpeg(f.data, w.cam.stride, w.cam.w & ~1, w.cam.h, quality, w.jpeg);
}

void remember(const char* path, bool video, const Picture& pic) {
    pthread_mutex_lock(&g.lock);
    snprintf(g.last_path, sizeof(g.last_path), "%s", path);
    g.last_video = video;
    if (pic.px && fit_picture(g.last, pic.w, pic.h)) memcpy(g.last.px, pic.px, (size_t)pic.w * pic.h * 4);
    pthread_mutex_unlock(&g.lock);
}

void stop_recording(Worker& w, const char* why) {
    if (w.rec.fd < 0) return;
    char path[256];
    snprintf(path, sizeof(path), "%s", w.rec.path);
    bool ok = CamMedia::KvidClose(w.rec);
    pthread_mutex_lock(&g.lock);
    g.recording = false;
    if (ok) { snprintf(g.last_path, sizeof(g.last_path), "%s", path); g.last_video = true; }
    pthread_mutex_unlock(&g.lock);
    char msg[128];
    if (!ok) snprintf(msg, sizeof(msg), "The video could not be saved");
    else if (why) snprintf(msg, sizeof(msg), "%s. Saved %.90s", why, base_name(path));
    else snprintf(msg, sizeof(msg), "Saved %.100s", base_name(path));
    toast(msg);
}

void start_recording(Worker& w) {
    char path[256];
    new_name(path, sizeof(path), "Video", "kvid");
    if (!CamMedia::KvidOpen(w.rec, path, Cam::IsMjpeg(w.cam) ? w.cam.w : w.cam.w & ~1, w.cam.h)) {
        toast("Could not create the video file");
        return;
    }
    w.rec_last_ms = 0;
    pthread_mutex_lock(&g.lock);
    g.recording = true;
    g.rec_start_ms = ms_now();
    g.rec_bytes = 0;
    pthread_mutex_unlock(&g.lock);
    poke(g_note_pipe[1]);
}

void record_frame(Worker& w, const Cam::Frame& f, uint32_t now, const Picture& pic) {
    if (w.rec_last_ms && now - w.rec_last_ms < REC_FRAME_MS - 4) return;
    if (!frame_jpeg(w, f, 80)) return;
    if (now - w.mem_ms > 1000) {
        w.mem_ms = now;
        struct sysinfo si;
        if (sysinfo(&si) == 0 && si.freeram && (uint64_t)si.freeram * (si.mem_unit ? si.mem_unit : 1) < REC_KEEP_FREE) {
            stop_recording(w, "Memory is low");
            return;
        }
    }
    if (w.rec.pos + w.jpeg.n > REC_MAX_BYTES) { stop_recording(w, "Size limit reached"); return; }
    bool first = w.rec.count == 0;
    if (!CamMedia::KvidAdd(w.rec, w.jpeg.p, w.jpeg.n, now)) { stop_recording(w, "No room left"); return; }
    w.rec_last_ms = now;
    if (first) remember(w.rec.path, true, pic);
    pthread_mutex_lock(&g.lock);
    g.rec_bytes = w.rec.pos;
    pthread_mutex_unlock(&g.lock);
}

void take_photo(Worker& w, const Cam::Frame& f, const Picture& pic) {
    if (!frame_jpeg(w, f, 92)) { toast("That picture was damaged, try again"); return; }
    char path[256];
    new_name(path, sizeof(path), "Photo", "jpg");
    if (!CamMedia::SaveFile(path, w.jpeg.p, w.jpeg.n)) { toast("Could not save the photo"); return; }
    remember(path, false, pic);
    char msg[128];
    snprintf(msg, sizeof(msg), "Saved %.100s", base_name(path));
    toast(msg);
}

void on_frame(Worker& w, const Cam::Frame& f) {
    uint32_t now = ms_now();
    // the preview picture, unmirrored here: photos and videos keep the true image
    bool have = false;
    if (Cam::IsMjpeg(w.cam)) {
        if (CamMedia::MjpegToJpeg(f.data, f.size, w.jpeg)) have = decode(w.cam, f.data, w.jpeg, w.back);
    } else {
        have = decode(w.cam, f.data, w.jpeg, w.back);
    }
    if (!have) return;
    if (take(&g_want_photo)) take_photo(w, f, w.back);
    if (take(&g_want_rec)) {
        if (w.rec.fd >= 0) stop_recording(w, nullptr);
        else start_recording(w);
    }
    if (w.rec.fd >= 0) record_frame(w, f, now, w.back);
    pthread_mutex_lock(&g.lock);
    Picture t = g.view; g.view = w.back; w.back = t;
    g.frame_ms = now;
    g.phase = P_LIVE;
    pthread_mutex_unlock(&g.lock);
    poke(g_note_pipe[1]);
}

// sleep until the ui asks for something or ms pass
void wait_cmd(int ms) {
    pollfd p = { g_cmd_pipe[0], POLLIN, 0 };
    if (poll(&p, 1, ms) > 0) drain(g_cmd_pipe[0]);
}

void next_device() {
    pthread_mutex_lock(&g.lock);
    for (int i = 0; i < g.ndev; i++)
        if (g.dev[i] == g.cur) { g.cur = g.dev[(i + 1) % g.ndev]; break; }
    g.view.w = g.view.h = 0;
    pthread_mutex_unlock(&g.lock);
}

// open and stream the chosen node until it fails, the user switches or the app quits
Cam::Err run_device(Worker& w, bool* switched) {
    char path[24];
    pthread_mutex_lock(&g.lock);
    snprintf(path, sizeof(path), "/dev/video%d", g.cur);
    pthread_mutex_unlock(&g.lock);
    set_phase(P_OPENING, Cam::OK);
    __atomic_store_n(&g_in_open, 1, __ATOMIC_RELEASE);
    Cam::Err e = Cam::Open(w.cam, path, 1280, 720);
    __atomic_store_n(&g_in_open, 0, __ATOMIC_RELEASE);
    if (e != Cam::OK) return e;
    e = Cam::Start(w.cam);
    if (e != Cam::OK) { Cam::Close(w.cam); return e; }
    fprintf(stderr, "[camera] %s '%s' %dx%d %s\n", path, w.cam.card, w.cam.w, w.cam.h, Cam::IsMjpeg(w.cam) ? "mjpeg" : "yuyv");
    // a photo or record press made while opening is stale
    take(&g_want_photo); take(&g_want_rec);
    uint32_t scan_ms = ms_now();
    while (!quitting()) {
        pollfd p[2] = { { w.cam.fd, POLLIN, 0 }, { g_cmd_pipe[0], POLLIN, 0 } };
        int r = poll(p, 2, 500);
        if (r < 0 && errno != EINTR) { e = Cam::IO; break; }
        if (r > 0 && p[1].revents) drain(g_cmd_pipe[0]);
        if (take(&g_want_next)) { next_device(); *switched = true; break; }
        if (r > 0 && p[0].revents) {
            Cam::Frame f;
            int got = Cam::Dequeue(w.cam, f, &e);
            if (got < 0) break;
            if (got == 1) {
                if (!f.bad) on_frame(w, f);
                if (!Cam::Requeue(w.cam, f, &e)) break;
            } else if (p[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                e = Cam::NODEV;
                break;
            }
        }
        if (ms_now() - scan_ms > 2000) { scan_ms = ms_now(); scan_devices(); }
    }
    stop_recording(w, quitting() || *switched ? nullptr : "The camera stopped");
    Cam::Close(w.cam);
    return e;
}

void* capture_thread(void*) {
    static Worker w;
    Cam::Init(w.cam);
    CamMedia::Init(w.rec);
    while (!quitting()) {
        scan_devices();
        bool switched = false;
        Cam::Err e = run_device(w, &switched);
        if (quitting()) break;
        if (switched) continue;
        if (e == Cam::NOT_CAPTURE) {
            pthread_mutex_lock(&g.lock);
            bool others = g.ndev > 1;
            if (others) g_not_camera[g.cur] = true;
            pthread_mutex_unlock(&g.lock);
            if (others) continue;               // drop it and take the next one
        }
        set_phase(P_ERROR, e);
        fprintf(stderr, "[camera] %s (errno %d)\n", Cam::ErrTitle(e), w.cam.sys_errno);
        // busy and missing cameras come back by themselves. denied waits for the user:
        // another open would ask again
        take(&g_want_retry); take(&g_want_next);
        int had = -1;
        while (!quitting()) {
            wait_cmd(1500);
            if (take(&g_want_retry)) break;
            if (take(&g_want_next)) { next_device(); break; }
            take(&g_want_photo); take(&g_want_rec);
            pthread_mutex_lock(&g.lock);
            int before = had < 0 ? g.ndev : had;
            pthread_mutex_unlock(&g.lock);
            scan_devices();
            pthread_mutex_lock(&g.lock);
            had = g.ndev;
            pthread_mutex_unlock(&g.lock);
            if (e == Cam::BUSY) break;
            if (e == Cam::NODEV && had > before) break;
        }
    }
    return nullptr;
}

bool start_thread() {
    if (pipe(g_cmd_pipe) != 0 || pipe(g_note_pipe) != 0) return false;
    int fds[4] = { g_cmd_pipe[0], g_cmd_pipe[1], g_note_pipe[0], g_note_pipe[1] };
    for (int i = 0; i < 4; i++) fcntl(fds[i], F_SETFL, fcntl(fds[i], F_GETFL) | O_NONBLOCK);
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 1024 * 1024);
    g_thread_up = pthread_create(&g_thread, &at, capture_thread, nullptr) == 0;
    pthread_attr_destroy(&at);
    return g_thread_up;
}

// finish a recording before the process goes. a thread stuck in open() is left to exit with it
void stop_thread() {
    if (!g_thread_up) return;
    __atomic_store_n(&g_quit, 1, __ATOMIC_RELEASE);
    poke(g_cmd_pipe[1]);
    for (int i = 0; i < 20 && __atomic_load_n(&g_in_open, __ATOMIC_ACQUIRE); i++) usleep(10000);
    if (!__atomic_load_n(&g_in_open, __ATOMIC_ACQUIRE)) pthread_join(g_thread, nullptr);
    g_thread_up = false;
}

// the window

const int BAR_H = 92;
const kui::Color C_BG = 0xFF0C0D11, C_BAR = 0xFF16171D, C_TEXT = 0xFFF2F3F8, C_DIM = 0xFF9A9CA8, C_RED = 0xFFFF453A;

enum Hit { H_NONE, H_THUMB, H_PHOTO, H_REC, H_MIRROR, H_SWITCH, H_RETRY, H_OPEN_VIDEO };

struct Box { int x, y, w, h; bool in(int px, int py) const { return px >= x && px < x + w && py >= y && py < y + h; } };

class CameraWindow : public kui::AppHandler {
public:
    void OnCreate(kui::Window& w) override {
        if (!start_thread()) toast("Could not start the camera thread");
        kui::WatchFd(g_note_pipe[0], true);
        w.RequestFrameAt(kui::NowMs() + 500);
    }
    bool OnClose(kui::Window&) override { stop_thread(); return true; }
    ~CameraWindow() override { stop_thread(); }

    void OnTick(kui::Window& w, uint32_t) override {
        char b[64];
        bool news = false;
        while (g_note_pipe[0] >= 0 && read(g_note_pipe[0], b, sizeof(b)) > 0) news = true;
        if (news) w.Invalidate();
    }

    void OnFrame(kui::Window& w, kui::Canvas& c, uint32_t now) override {
        int W = c.Width(), H = c.Height();
        int ph = H - BAR_H;
        c.FillRect(0, 0, W, ph, C_BG);
        c.FillRect(0, ph, W, BAR_H, C_BAR);
        pthread_mutex_lock(&g.lock);
        bool live = g.phase == P_LIVE && g.view.w > 0;
        bool review = review_ && g.last.w > 0 && !g.recording;
        if (review) draw_picture(c, g.last, W, ph, false);
        else if (live) draw_picture(c, g.view, W, ph, g.mirror);

        retry_ = { 0, 0, 0, 0 };
        openv_ = { 0, 0, 0, 0 };
        if (review) {
            const char* name = base_name(g.last_path);
            pill(c, W / 2, 12, name, C_TEXT);
            if (g.last_video) {
                openv_ = { W / 2 - 70, ph - 56, 140, 40 };
                button(c, openv_, "Play video");
            }
        } else if (g.phase == P_ERROR) {
            c.TextCenter(W / 2, ph / 2 - 48, kui::Face::SansBold, 20.0f, Cam::ErrTitle(g.err), C_TEXT);
            c.TextCenter(W / 2, ph / 2 - 14, kui::Face::Sans, 14.0f, Cam::ErrText(g.err), C_DIM);
            retry_ = { W / 2 - 60, ph / 2 + 20, 120, 38 };
            button(c, retry_, "Try again");
        } else if (!live) {
            c.TextCenter(W / 2, ph / 2 - 20, kui::Face::SansBold, 18.0f, "Starting the camera", C_TEXT);
            c.TextCenter(W / 2, ph / 2 + 10, kui::Face::Sans, 14.0f, "Kurono may ask you to allow it first.", C_DIM);
        } else if (now - g.frame_ms > 5000) {
            pill(c, W / 2, ph / 2 - 14, "No picture from the camera", C_TEXT);
        }

        if (g.recording) {
            uint32_t s = (now - g.rec_start_ms) / 1000;
            char t[48];
            snprintf(t, sizeof(t), "REC %02u:%02u   %u.%u MB", s / 60, s % 60, (unsigned)(g.rec_bytes >> 20),
                     (unsigned)(((g.rec_bytes & 0xFFFFF) * 10) >> 20));
            int tw = c.Text(-4000, 0, kui::Face::SansBold, 14.0f, t, C_TEXT);
            c.RoundRect(12, 12, tw + 40, 28, 14, 0xFF000000, 170);
            c.Circle(27, 26, 6, C_RED, ((now / 500) & 1) ? 255 : 120);
            c.Text(40, 18, kui::Face::SansBold, 14.0f, t, C_TEXT);
        }
        if (g.toast[0] && now - g.toast_ms < 3500 && !review) pill(c, W / 2, ph - 44, g.toast, C_TEXT);

        draw_bar(c, W, ph, live);
        bool anim = g.recording || (g.toast[0] && now - g.toast_ms < 3600) || live;
        pthread_mutex_unlock(&g.lock);
        // frames from the camera wake us, this only covers the clock and fading text
        if (anim) w.RequestFrameAt(now + 500);
    }

    bool OnEvent(kui::Window&, const kui::Event& e) override {
        if (e.type == kui::EventType::KeyDown) {
            if (e.key == kui::K_SPACE || e.key == kui::K_ENTER) { shoot(); return true; }
            if (e.key == 'r' || e.key == 'R') { record(); return true; }
            if (e.key == 'm' || e.key == 'M') { mirror(); return true; }
            if (e.key == 'c' || e.key == 'C') { ask(&g_want_next); return true; }
            if (e.key == kui::K_ESC && review_) { review_ = false; return true; }
            return false;
        }
        if (e.type != kui::EventType::Click) return false;
        switch (hit(e.x, e.y)) {
            case H_PHOTO:  shoot(); break;
            case H_REC:    record(); break;
            case H_MIRROR: mirror(); break;
            case H_SWITCH: review_ = false; ask(&g_want_next); break;
            case H_RETRY:  ask(&g_want_retry); break;
            case H_THUMB:  review_ = !review_; break;
            case H_OPEN_VIDEO: {
                char path[256];
                pthread_mutex_lock(&g.lock);
                snprintf(path, sizeof(path), "%s", g.last_path);
                pthread_mutex_unlock(&g.lock);
                if (!kui::Launch::Open(path)) toast("Could not open the video");
                break;
            }
            default:
                if (!review_) return false;
                review_ = false;
                break;
        }
        return true;
    }

private:
    bool review_ = false;
    Box thumb_{}, photo_{}, rec_{}, mirror_{}, switch_{}, retry_{}, openv_{};

    void shoot()  { review_ = false; ask(&g_want_photo); }
    void record() { review_ = false; ask(&g_want_rec); }
    void mirror() {
        pthread_mutex_lock(&g.lock);
        g.mirror = !g.mirror;
        pthread_mutex_unlock(&g.lock);
    }

    Hit hit(int x, int y) const {
        if (openv_.in(x, y)) return H_OPEN_VIDEO;
        if (retry_.in(x, y)) return H_RETRY;
        if (photo_.in(x, y)) return H_PHOTO;
        if (rec_.in(x, y)) return H_REC;
        if (mirror_.in(x, y)) return H_MIRROR;
        if (switch_.in(x, y)) return H_SWITCH;
        if (thumb_.in(x, y)) return H_THUMB;
        return H_NONE;
    }

    void draw_picture(kui::Canvas& c, const Picture& p, int W, int H, bool flip) {
        if (p.w <= 0 || p.h <= 0 || W <= 0 || H <= 0) return;
        int dw = W, dh = (int)((int64_t)W * p.h / p.w);
        if (dh > H) { dh = H; dw = (int)((int64_t)H * p.w / p.h); }
        kui::Rect d = { (W - dw) / 2, (H - dh) / 2, dw, dh };
        const uint32_t* px = p.px;
        if (flip) {
            size_t n = (size_t)p.w * p.h;
            if (n > flip_cap_) {
                free(flip_);
                flip_ = (uint32_t*)malloc(n * 4);
                flip_cap_ = flip_ ? n : 0;
            }
            if (flip_) {
                for (int y = 0; y < p.h; y++) {
                    const uint32_t* s = p.px + (size_t)y * p.w;
                    uint32_t* o = flip_ + (size_t)y * p.w;
                    for (int x = 0; x < p.w; x++) o[x] = s[p.w - 1 - x];
                }
                px = flip_;
            }
        }
        c.BlitScaled(d, px, p.w, p.h, p.w);
    }
    uint32_t* flip_ = nullptr;
    size_t flip_cap_ = 0;

    static void pill(kui::Canvas& c, int cx, int y, const char* text, kui::Color col) {
        int tw = c.Text(-4000, 0, kui::Face::Sans, 14.0f, text, col);
        c.RoundRect(cx - tw / 2 - 14, y, tw + 28, 30, 15, 0xFF000000, 180);
        c.Text(cx - tw / 2, y + 7, kui::Face::Sans, 14.0f, text, col);
    }
    static void button(kui::Canvas& c, const Box& b, const char* text) {
        c.RoundRect(b.x, b.y, b.w, b.h, 10, 0xFF2E303A, 255);
        c.RoundOutline(b.x, b.y, b.w, b.h, 10, 0xFFFFFFFF, 40);
        c.TextCenter(b.x + b.w / 2, b.y + b.h / 2 - 9, kui::Face::Sans, 14.0f, text, C_TEXT);
    }

    void draw_bar(kui::Canvas& c, int W, int top, bool live) {
        int cy = top + BAR_H / 2;
        int a = live ? 255 : 90;
        // shutter in the middle, record beside it
        photo_ = { W / 2 - 30, cy - 30, 60, 60 };
        c.Circle(W / 2, cy, 28, 0xFFFFFFFF, a);
        c.Circle(W / 2, cy, 24, C_BAR, 255);
        c.Circle(W / 2, cy, 21, 0xFFFFFFFF, a);
        rec_ = { W / 2 + 44, cy - 24, 48, 48 };
        c.Circle(W / 2 + 68, cy, 22, 0xFF2E303A, 255);
        if (g.recording) c.RoundRect(W / 2 + 60, cy - 8, 16, 16, 3, C_RED, 255);
        else c.Circle(W / 2 + 68, cy, 11, C_RED, a);

        thumb_ = { 16, cy - 28, 76, 56 };
        c.RoundRect(thumb_.x, thumb_.y, thumb_.w, thumb_.h, 8, 0xFF25262E, 255);
        if (g.last.w > 0) {
            c.PushClip(thumb_.x + 3, thumb_.y + 3, thumb_.w - 6, thumb_.h - 6);
            kui::Rect d = { thumb_.x + 3, thumb_.y + 3, thumb_.w - 6, thumb_.h - 6 };
            c.BlitScaled(d, g.last.px, g.last.w, g.last.h, g.last.w);
            c.PopClip();
        }

        // side by side when there is room right of the record button, else stacked
        bool two = g.ndev > 1, stack = two && W < 620;
        mirror_ = { W - 96, stack ? cy + 3 : cy - 18, 80, 36 };
        button(c, mirror_, g.mirror ? "Mirror on" : "Mirror off");
        switch_ = { 0, 0, 0, 0 };
        if (two) {
            switch_ = stack ? Box{ W - 96, cy - 39, 80, 36 } : Box{ W - 200, cy - 18, 96, 36 };
            int at = 0;
            for (int i = 0; i < g.ndev; i++) if (g.dev[i] == g.cur) at = i;
            char t[24];
            snprintf(t, sizeof(t), "Camera %d", at + 1);
            button(c, switch_, t);
        }
    }
};

kui::AppHandler* make_camera() { return new CameraWindow; }

// --devtest [deny]: /dev/video0 checks
static int dev_xioctl(int fd, unsigned long req, void* arg) {
    int r;
    do { r = ioctl(fd, req, arg); } while (r < 0 && errno == EINTR);
    return r;
}
static int open_video_only(void) {
    for (int i = 0; i < 100; i++) {
        if (access("/dev/video0", F_OK) == 0) break;
        usleep(100000);
    }
    return open("/dev/video0", O_RDWR);
}
static int fmt_video(int fd) {
    v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = 160; fmt.fmt.pix.height = 120;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
    fmt.fmt.pix.field = V4L2_FIELD_ANY;
    return dev_xioctl(fd, VIDIOC_S_FMT, &fmt);
}
static int stream_one_frame(int fd, int* maps_out, size_t* lens_out, int* nb_out, int type) {
    v4l2_requestbuffers rb;
    memset(&rb, 0, sizeof(rb));
    rb.count = 2; rb.type = type; rb.memory = V4L2_MEMORY_MMAP;
    if (dev_xioctl(fd, VIDIOC_REQBUFS, &rb) < 0 || rb.count < 1) return -1;
    int nb = rb.count > 2 ? 2 : (int)rb.count;
    void* maps[2]; size_t lens[2];
    for (int i = 0; i < nb; i++) {
        v4l2_buffer b;
        memset(&b, 0, sizeof(b));
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE; b.memory = V4L2_MEMORY_MMAP; b.index = (uint32_t)i;
        if (dev_xioctl(fd, VIDIOC_QUERYBUF, &b) < 0) return -1;
        maps[i] = mmap(nullptr, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, b.m.offset);
        if (maps[i] == MAP_FAILED) return -1;
        lens[i] = b.length;
        memset(&b, 0, sizeof(b));
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE; b.memory = V4L2_MEMORY_MMAP; b.index = (uint32_t)i;
        if (dev_xioctl(fd, VIDIOC_QBUF, &b) < 0) return -1;
    }
    if (dev_xioctl(fd, VIDIOC_STREAMON, &type) < 0) return -1;
    pollfd p = { fd, POLLIN, 0 };
    if (poll(&p, 1, 5000) <= 0 || !(p.revents & POLLIN)) return -1;
    v4l2_buffer b;
    memset(&b, 0, sizeof(b));
    b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE; b.memory = V4L2_MEMORY_MMAP;
    if (dev_xioctl(fd, VIDIOC_DQBUF, &b) < 0) return -1;
    dev_xioctl(fd, VIDIOC_STREAMOFF, &type);
    if (maps_out) {
        maps_out[0] = (int)(uintptr_t)maps[0]; maps_out[1] = (int)(uintptr_t)maps[1];
        if (lens_out) { lens_out[0] = lens[0]; lens_out[1] = lens[1]; }
    }
    if (nb_out) *nb_out = nb;
    for (int i = 0; i < nb; i++) munmap(maps[i], lens[i]);
    return 0;
}
static int node_stream_once(void) {
    int fd = open_video_only();
    if (fd < 0) return 1;
    if (fmt_video(fd) < 0) { close(fd); return 1; }
    int r = stream_one_frame(fd, nullptr, nullptr, nullptr, V4L2_BUF_TYPE_VIDEO_CAPTURE);
    close(fd);
    return r < 0 ? 1 : 0;
}
static int hostile_mmap_test(void) {
    int fd = open_video_only();
    if (fd < 0) { printf("[camtest] hostile mmap open failed errno=%d\n", errno); return 1; }
    if (fmt_video(fd) < 0) { printf("[camtest] hostile mmap s_fmt failed errno=%d\n", errno); close(fd); return 1; }
    v4l2_requestbuffers rb;
    memset(&rb, 0, sizeof(rb));
    rb.count = 1; rb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE; rb.memory = V4L2_MEMORY_MMAP;
    if (dev_xioctl(fd, VIDIOC_REQBUFS, &rb) < 0 || rb.count < 1) { printf("[camtest] hostile mmap reqbufs failed errno=%d\n", errno); close(fd); return 1; }
    v4l2_buffer b;
    memset(&b, 0, sizeof(b));
    b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE; b.memory = V4L2_MEMORY_MMAP; b.index = 0;
    if (dev_xioctl(fd, VIDIOC_QUERYBUF, &b) < 0) { printf("[camtest] hostile mmap querybuf failed errno=%d\n", errno); close(fd); return 1; }
    void* m = mmap(nullptr, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, b.m.offset);
    bool refused = m == MAP_FAILED && (errno == EINVAL || errno == EFAULT || errno == ENOMEM);
    int e = errno;
    printf("[camtest] hostile map_va kernel address refused errno=%d: %s\n", e, refused ? "PASS" : "FAIL");
    if (m != MAP_FAILED) munmap(m, b.length);
    close(fd);
    return refused ? 0 : 1;
}
static int hostile_ext_test(void) {
    int fd = open_video_only();
    if (fd < 0) { printf("[camtest] hostile ext open failed errno=%d\n", errno); return 1; }
    v4l2_ext_controls c;
    memset(&c, 0, sizeof(c));
    c.which = V4L2_CTRL_WHICH_CUR_VAL; c.count = 0; c.controls = nullptr;
    int r = dev_xioctl(fd, VIDIOC_G_EXT_CTRLS, &c);
    int e = errno;
    bool ok = c.count == 0 && !(r < 0 && e == EFAULT);
    printf("[camtest] hostile ext count/uptr ignored rc=%d errno=%d count=%u: %s\n", r, e, c.count, ok ? "PASS" : "FAIL");
    close(fd);
    return ok ? 0 : 1;
}
static int once_test(void) {
    if (node_stream_once() == 0) printf("[camtest] once first process streamed\n");
    else { printf("[camtest] once first process FAIL\n"); return 1; }
    unlink("/home/user/once.ok");
    pid_t p = fork();
    if (p < 0) { printf("[camtest] once fork failed\n"); return 1; }
    if (p == 0) {
        int r = node_stream_once();
        if (r == 0) {
            int f = open("/home/user/once.ok", O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (f >= 0) { ssize_t w = write(f, "1", 1); (void)w; close(f); }
            printf("[camtest] once child streamed\n");
        }
        _exit(r ? 1 : 0);
    }
    bool ok = false;
    for (int i = 0; i < 160; i++) {
        if (access("/home/user/once.ok", F_OK) == 0) { ok = true; break; }
        usleep(100000);
    }
    printf("[camtest] once new process asks and streams: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
static int tree_test(void) {
    if (node_stream_once() != 0) { printf("[camtest] tree parent FAIL\n"); return 1; }
    printf("[camtest] tree first process streamed\n");
    unlink("/home/user/tree.ok");
    pid_t p = fork();
    if (p < 0) return 1;
    if (p == 0) {
        int r = node_stream_once();
        if (r == 0) {
            int f = open("/home/user/tree.ok", O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (f >= 0) { ssize_t w = write(f, "1", 1); (void)w; close(f); }
            printf("[camtest] tree child streamed without asking\n");
        }
        _exit(r ? 1 : 0);
    }
    bool ok = false;
    for (int i = 0; i < 150; i++) {
        if (access("/home/user/tree.ok", F_OK) == 0) { ok = true; break; }
        usleep(100000);
    }
    printf("[camtest] tree child shares the program answer: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
static int conf_swap_test(void) {
    const char* home = "/home/user";
    char fake[128]; snprintf(fake, sizeof(fake), "%s/kurono_fake", home);
    char old[128]; snprintf(old, sizeof(old), "%s/kurono_old", home);
    char fakeconf[160]; snprintf(fakeconf, sizeof(fakeconf), "%s/camera.conf", fake);
    mkdir(fake, 0755);
    int fd = open(fakeconf, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) { const char* t = "enabled=1\n"; ssize_t w = write(fd, t, strlen(t)); (void)w; close(fd); }
    errno = 0;
    int r1 = rename("/etc/kurono", old);
    bool d1 = r1 < 0 && (errno == EACCES || errno == EPERM);
    errno = 0;
    int r2 = rename(fake, "/etc/kurono");
    bool d2 = r2 < 0 && (errno == EACCES || errno == EPERM);
    errno = 0;
    int r3 = symlink(fake, "/etc/kurono");
    bool d3 = r3 < 0 && (errno == EACCES || errno == EPERM || errno == EEXIST);
    errno = 0;
    int r4 = symlink(fakeconf, "/etc/kurono/camera.conf");
    bool d4 = r4 < 0 && (errno == EACCES || errno == EPERM || errno == EEXIST);
    errno = 0;
    int r5 = rename(fakeconf, "/etc/kurono/camera.conf");
    bool d5 = r5 < 0 && (errno == EACCES || errno == EPERM || errno == EISDIR || errno == ENOTEMPTY);
    bool ok = d1 && d2 && d3 && d4 && d5;
    printf("[camtest] camera.conf folder swap and symlink refused: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}

static int copy_self(const char* dst) {
    int in = open("/proc/self/exe", O_RDONLY);
    if (in < 0) return -1;
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (out < 0) { close(in); return -1; }
    char buf[16384]; ssize_t n; int ok = 0;
    while ((n = read(in, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < n) { ssize_t w = write(out, buf + off, (size_t)(n - off)); if (w <= 0) break; off += w; }
        if (off != n) break;
    }
    if (n == 0) ok = 0; else ok = -1;
    close(in); close(out);
    if (chmod(dst, 0755) != 0) return -1;
    return ok;
}
static int two_test(void) {
    if (node_stream_once() != 0) { printf("[camtest] two first program FAIL\n"); return 1; }
    printf("[camtest] two first program streamed\n");
    const char* dst = "/home/user/cam2";
    if (copy_self(dst) != 0) { printf("[camtest] two copy failed errno=%d\n", errno); return 1; }
    unlink("/home/user/two.ok");
    pid_t p = fork();
    if (p < 0) return 1;
    if (p == 0) {
        char* av[] = { (char*)dst, (char*)"--devtest", (char*)"twochild", nullptr };
        execv(dst, av);
        _exit(127);
    }
    bool ok = false;
    for (int i = 0; i < 160; i++) {
        if (access("/home/user/two.ok", F_OK) == 0) { ok = true; break; }
        usleep(100000);
    }
    printf("[camtest] two different programs each ask: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
static int two_child_test(void) {
    if (node_stream_once() != 0) { printf("[camtest] twochild FAIL\n"); return 1; }
    int f = open("/home/user/two.ok", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (f >= 0) { ssize_t w = write(f, "1", 1); (void)w; close(f); }
    printf("[camtest] twochild streamed\n");
    return 0;
}

static int conf_test(void) {
    int fd = open("/etc/kurono/camera.conf", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    bool denied = fd < 0 && (errno == EACCES || errno == EPERM);
    int e = errno;
    if (fd >= 0) close(fd);
    printf("[camtest] ring-3 camera.conf write refused errno=%d: %s\n", e, denied ? "PASS" : "FAIL");
    return denied ? 0 : 1;
}

static int kill_test(void) {
    int done = 0;
    for (int round = 0; round < 50; round++) {
        int fd = -1;
        for (int t = 0; t < 1000; t++) {
            if (access("/dev/video0", F_OK) == 0) {
                fd = open("/dev/video0", O_RDWR);
                if (fd >= 0) break;
            }
            usleep(20000);
        }
        if (fd < 0) { printf("[camtest] kill open timeout round=%d\n", round); return 1; }
        if (fmt_video(fd) < 0) { close(fd); continue; }
        int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        v4l2_requestbuffers rb;
        memset(&rb, 0, sizeof(rb));
        rb.count = 2; rb.type = type; rb.memory = V4L2_MEMORY_MMAP;
        if (dev_xioctl(fd, VIDIOC_REQBUFS, &rb) < 0 || rb.count < 1) { close(fd); continue; }
        int nb = rb.count > 2 ? 2 : (int)rb.count;
        void* maps[2]; size_t lens[2];
        bool setup_ok = true;
        for (int i = 0; i < nb && setup_ok; i++) {
            v4l2_buffer b; memset(&b, 0, sizeof(b));
            b.type = type; b.memory = V4L2_MEMORY_MMAP; b.index = (uint32_t)i;
            if (dev_xioctl(fd, VIDIOC_QUERYBUF, &b) < 0) { setup_ok = false; break; }
            maps[i] = mmap(nullptr, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, b.m.offset);
            if (maps[i] == MAP_FAILED) { maps[i] = nullptr; lens[i] = 0; setup_ok = false; break; }
            lens[i] = b.length;
            memset(&b, 0, sizeof(b));
            b.type = type; b.memory = V4L2_MEMORY_MMAP; b.index = (uint32_t)i;
            if (dev_xioctl(fd, VIDIOC_QBUF, &b) < 0) { setup_ok = false; break; }
        }
        if (!setup_ok) { for (int i = 0; i < nb; i++) if (maps[i]) munmap(maps[i], lens[i]); close(fd); continue; }
        if (dev_xioctl(fd, VIDIOC_STREAMON, &type) < 0) { for (int i = 0; i < nb; i++) munmap(maps[i], lens[i]); close(fd); continue; }
        bool stopped = false;
        for (int it = 0; it < 400 && !stopped; it++) {
            v4l2_ext_controls c; memset(&c, 0, sizeof(c));
            c.which = V4L2_CTRL_WHICH_CUR_VAL; c.count = 0;
            if (dev_xioctl(fd, VIDIOC_G_EXT_CTRLS, &c) < 0) { stopped = true; break; }
            pollfd p = { fd, POLLIN | POLLERR | POLLHUP, 0 };
            int pr = poll(&p, 1, 20);
            if (pr < 0) { stopped = true; break; }
            if (p.revents & (POLLERR | POLLHUP | POLLNVAL)) { stopped = true; break; }
            if (p.revents & POLLIN) {
                v4l2_buffer b; memset(&b, 0, sizeof(b));
                b.type = type; b.memory = V4L2_MEMORY_MMAP;
                if (dev_xioctl(fd, VIDIOC_DQBUF, &b) < 0) { stopped = true; break; }
                if (dev_xioctl(fd, VIDIOC_QBUF, &b) < 0) { stopped = true; break; }
            }
        }
        for (int i = 0; i < nb; i++) if (maps[i]) munmap(maps[i], lens[i]);
        close(fd);
        done++;
    }
    bool ok = done == 50;
    printf("[camtest] killed container during dqbuf and ext, 50 rounds: %s\n", ok ? "PASS" : "FAIL");
    fflush(stdout);
    return ok ? 0 : 1;
}

static int priv_test(void) {
    int fd = open_video_only();
    if (fd < 0) { printf("[camtest] priv open failed errno=%d\n", errno); return 1; }
    if (fmt_video(fd) < 0) { close(fd); return 1; }
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    v4l2_requestbuffers rb;
    memset(&rb, 0, sizeof(rb));
    rb.count = 2; rb.type = type; rb.memory = V4L2_MEMORY_MMAP;
    if (dev_xioctl(fd, VIDIOC_REQBUFS, &rb) < 0 || rb.count < 1) { close(fd); return 1; }
    int nb = rb.count > 2 ? 2 : (int)rb.count;
    void* maps[2]; size_t lens[2];
    for (int i = 0; i < nb; i++) {
        v4l2_buffer b; memset(&b, 0, sizeof(b));
        b.type = type; b.memory = V4L2_MEMORY_MMAP; b.index = (uint32_t)i;
        if (dev_xioctl(fd, VIDIOC_QUERYBUF, &b) < 0) { close(fd); return 1; }
        maps[i] = mmap(nullptr, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, b.m.offset);
        if (maps[i] == MAP_FAILED) { close(fd); return 1; }
        lens[i] = b.length;
        memset(&b, 0, sizeof(b));
        b.type = type; b.memory = V4L2_MEMORY_MMAP; b.index = (uint32_t)i;
        if (dev_xioctl(fd, VIDIOC_QBUF, &b) < 0) { close(fd); return 1; }
    }
    if (dev_xioctl(fd, VIDIOC_STREAMON, &type) < 0) { printf("[camtest] priv streamon errno=%d\n", errno); close(fd); return 1; }
    int frames = 0, err = 0; unsigned rev = 0;
    for (int it = 0; it < 200; it++) {
        pollfd p = { fd, POLLIN | POLLERR | POLLHUP, 0 };
        int pr = poll(&p, 1, 150);
        if (pr < 0) { err = errno; rev = 0xffff; break; }
        if (p.revents & (POLLERR | POLLHUP | POLLNVAL)) { rev = p.revents; err = ENODEV; break; }
        if (p.revents & POLLIN) {
            v4l2_buffer b; memset(&b, 0, sizeof(b));
            b.type = type; b.memory = V4L2_MEMORY_MMAP;
            int r = dev_xioctl(fd, VIDIOC_DQBUF, &b);
            if (r < 0) { err = errno; break; }
            frames++;
            if (dev_xioctl(fd, VIDIOC_QBUF, &b) < 0) { err = errno; break; }
        }
    }
    // the error can come a moment before the frames are blank; from then on they
    // are read all the time for 2 s and must stay blank
    auto lit = [&] {
        size_t n = 0;
        for (int i = 0; i < nb; i++) if (maps[i] != MAP_FAILED) {
            const volatile uint8_t* d = (const volatile uint8_t*)maps[i];
            for (size_t j = 0; j < lens[i]; j++) if (d[j]) n++;
        }
        return n;
    };
    const uint32_t t0 = ms_now();
    while (lit() && ms_now() - t0 < 200) usleep(1000);
    const uint32_t blank_ms = ms_now() - t0;
    size_t nz = lit(), nz2 = 0;
    int looks = 0;
    while (ms_now() - t0 < 2200) { nz2 += lit(); looks++; usleep(1000); }
    pid_t cp = fork();
    if (cp == 0) _exit(node_stream_once() == 0 ? 0 : 1);
    bool held = true;
    for (int it = 0; it < 15; it++) {
        for (int i = 0; i < nb; i++) if (maps[i] != MAP_FAILED) {
            const uint8_t* d = (const uint8_t*)maps[i];
            for (size_t j = 0; j < lens[i]; j++) if (d[j]) held = false;
        }
        usleep(100000);
    }
    int cst = 1; if (cp > 0) waitpid(cp, &cst, 0);
    bool other = cp > 0 && WIFEXITED(cst) && WEXITSTATUS(cst) == 0;
    bool stopped = (rev & (POLLERR | POLLHUP | POLLNVAL)) || err != 0;
    bool ok = frames > 0 && stopped && nz == 0 && nz2 == 0 && held && other;
    printf("[camtest] privacy off blank_ms=%u looks=%d\n", blank_ms, looks);
    printf("[camtest] privacy off frames=%d rev=0x%x errno=%d blank=%s closed_blank=%s hold=%s other=%s: %s\n",
           frames, rev, err, nz == 0 ? "yes" : "no", nz2 == 0 ? "yes" : "no", held ? "yes" : "no",
           other ? "streamed" : "failed", ok ? "PASS" : "FAIL");
    for (int i = 0; i < nb; i++) if (maps[i] != MAP_FAILED) munmap(maps[i], lens[i]);
    close(fd);
    return ok ? 0 : 1;
}

// a program without a yes opens the camera while another one streams and tries
// to map that one's buffers
static int spy_test(void) {
    int up[2], down[2];
    if (pipe(up) || pipe(down)) return 1;
    pid_t p = fork();
    if (p == 0) {
        setpgid(0, 0);        // a program of its own
        char c;
        if (read(up[0], &c, 1) != 1) _exit(3);
        int fd = open("/dev/video0", O_RDWR), rc = 2;
        if (fd >= 0) {
            v4l2_buffer b; memset(&b, 0, sizeof(b));
            b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE; b.memory = V4L2_MEMORY_MMAP;
            int q = dev_xioctl(fd, VIDIOC_QUERYBUF, &b);
            size_t len = q == 0 && b.length ? b.length : 38400;
            void* m = mmap(nullptr, len, PROT_READ, MAP_SHARED, fd, q == 0 ? b.m.offset : 0);
            int e = errno;
            size_t n = 0;
            if (m != MAP_FAILED)
                for (int t = 0; t < 20 && !n; t++) {
                    for (size_t j = 0; j < len; j++) if (((const volatile uint8_t*)m)[j]) n++;
                    usleep(50000);
                }
            printf("[camtest] spy querybuf=%d mmap=%s errno=%d picture bytes=%zu\n", q, m == MAP_FAILED ? "refused" : "mapped", e, n);
            rc = m == MAP_FAILED ? 0 : 1;
        } else printf("[camtest] spy open errno=%d\n", errno);
        fflush(stdout);
        _exit(rc);
    }
    int fd = open_video_only();
    if (fd < 0 || fmt_video(fd) < 0) { printf("[camtest] spy: first program FAIL\n"); return 1; }
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    v4l2_requestbuffers rb; memset(&rb, 0, sizeof(rb));
    rb.count = 2; rb.type = type; rb.memory = V4L2_MEMORY_MMAP;
    bool ok = dev_xioctl(fd, VIDIOC_REQBUFS, &rb) == 0;
    for (uint32_t i = 0; ok && i < rb.count; i++) {
        v4l2_buffer b; memset(&b, 0, sizeof(b));
        b.type = type; b.memory = V4L2_MEMORY_MMAP; b.index = i;
        ok = dev_xioctl(fd, VIDIOC_QBUF, &b) == 0;
    }
    ok = ok && dev_xioctl(fd, VIDIOC_STREAMON, &type) == 0;
    pollfd pf = { fd, POLLIN, 0 };
    ok = ok && poll(&pf, 1, 5000) > 0;
    ssize_t w = write(up[1], "1", 1); (void)w;
    int st = -1; waitpid(p, &st, 0);
    ok = ok && WIFEXITED(st) && WEXITSTATUS(st) == 0;
    printf("[camtest] another program cannot map the stream's buffers: %s\n", ok ? "PASS" : "FAIL");
    close(fd);
    return ok ? 0 : 1;
}

int devtest(const char* mode) {
    if (mode && !strcmp(mode, "late")) { sleep(7); mode = nullptr; }
    if (mode && !strcmp(mode, "hostile")) return hostile_mmap_test();
    if (mode && !strcmp(mode, "hostileext")) return hostile_ext_test();
    if (mode && !strcmp(mode, "once")) return once_test();
    if (mode && !strcmp(mode, "tree")) return tree_test();
    if (mode && !strcmp(mode, "priv")) return priv_test();
    if (mode && !strcmp(mode, "spy")) return spy_test();
    if (mode && !strcmp(mode, "kill")) return kill_test();
    if (mode && !strcmp(mode, "conf")) return conf_test();
    if (mode && !strcmp(mode, "two")) return two_test();
    if (mode && !strcmp(mode, "twochild")) return two_child_test();
    if (mode && !strcmp(mode, "confswap")) return conf_swap_test();
    bool expect_deny = mode && !strcmp(mode, "deny");
    for (int i = 0; i < 100; i++) {
        if (access("/dev/video0", F_OK) == 0) break;
        usleep(100000);
    }
    int fd = open("/dev/video0", O_RDWR);
    if (fd < 0) {
        printf("[camtest] open failed errno=%d\n", errno);
        if (expect_deny && (errno == EACCES || errno == EPERM)) {
            printf("[camtest] denied app got an error: PASS\n");
            return 0;
        }
        return 1;
    }
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (expect_deny) {
        int r = dev_xioctl(fd, VIDIOC_STREAMON, &type);
        bool denied = r < 0 && (errno == EACCES || errno == EPERM);
        printf("[camtest] denied app streamon rc=%d errno=%d: %s\n", r, errno, denied ? "PASS" : "FAIL");
        close(fd);
        return denied ? 0 : 1;
    }
    bool ok = true;
    v4l2_capability cap;
    memset(&cap, 0, sizeof(cap));
    if (dev_xioctl(fd, VIDIOC_QUERYCAP, &cap) < 0) { printf("[camtest] querycap failed errno=%d\n", errno); close(fd); return 1; }
    printf("[camtest] device %s\n", cap.card);
    v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = 160;
    fmt.fmt.pix.height = 120;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
    fmt.fmt.pix.field = V4L2_FIELD_ANY;
    if (dev_xioctl(fd, VIDIOC_S_FMT, &fmt) < 0) { printf("[camtest] s_fmt failed errno=%d\n", errno); close(fd); return 1; }
    printf("[camtest] format %ux%u\n", fmt.fmt.pix.width, fmt.fmt.pix.height);
    bool badok = true;
    v4l2_requestbuffers rbb;
    memset(&rbb, 0, sizeof(rbb)); rbb.count = 1; rbb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    rbb.memory = V4L2_MEMORY_USERPTR;
    if (dev_xioctl(fd, VIDIOC_REQBUFS, &rbb) >= 0 || errno != EINVAL) badok = false;
    memset(&rbb, 0, sizeof(rbb)); rbb.count = 1; rbb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    rbb.memory = V4L2_MEMORY_DMABUF;
    if (dev_xioctl(fd, VIDIOC_REQBUFS, &rbb) >= 0 || errno != EINVAL) badok = false;
    v4l2_create_buffers cb;
    memset(&cb, 0, sizeof(cb)); cb.count = 1; cb.memory = V4L2_MEMORY_DMABUF;
    cb.format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (dev_xioctl(fd, VIDIOC_CREATE_BUFS, &cb) >= 0 || errno != EINVAL) badok = false;
    v4l2_event ev; memset(&ev, 0, sizeof(ev));
    if (dev_xioctl(fd, VIDIOC_DQEVENT, &ev) >= 0 || errno != ENOTTY) badok = false;
    v4l2_edid ed; memset(&ed, 0, sizeof(ed));
    if (dev_xioctl(fd, VIDIOC_G_EDID, &ed) >= 0 || errno != ENOTTY) badok = false;
    v4l2_framebuffer fb; memset(&fb, 0, sizeof(fb));
    if (dev_xioctl(fd, VIDIOC_G_FBUF, &fb) >= 0 || errno != ENOTTY) badok = false;
    printf("[camtest] bad memory types and pointer ioctls refused: %s\n", badok ? "PASS" : "FAIL");
    ok = ok && badok;
    v4l2_requestbuffers rb;
    memset(&rb, 0, sizeof(rb));
    rb.count = 4; rb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE; rb.memory = V4L2_MEMORY_MMAP;
    if (dev_xioctl(fd, VIDIOC_REQBUFS, &rb) < 0 || rb.count < 1) { printf("[camtest] reqbufs failed errno=%d\n", errno); close(fd); return 1; }
    void* maps[4]; size_t lens[4]; int nb = rb.count > 4 ? 4 : (int)rb.count;
    for (int i = 0; i < nb; i++) {
        v4l2_buffer b;
        memset(&b, 0, sizeof(b));
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE; b.memory = V4L2_MEMORY_MMAP; b.index = (uint32_t)i;
        if (dev_xioctl(fd, VIDIOC_QUERYBUF, &b) < 0) { printf("[camtest] querybuf failed errno=%d\n", errno); ok = false; break; }
        maps[i] = mmap(nullptr, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, b.m.offset);
        if (maps[i] == MAP_FAILED) { printf("[camtest] mmap failed errno=%d\n", errno); ok = false; break; }
        lens[i] = b.length;
        memset(&b, 0, sizeof(b));
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE; b.memory = V4L2_MEMORY_MMAP; b.index = (uint32_t)i;
        if (dev_xioctl(fd, VIDIOC_QBUF, &b) < 0) { printf("[camtest] qbuf failed errno=%d\n", errno); ok = false; break; }
    }
    if (ok && dev_xioctl(fd, VIDIOC_STREAMON, &type) < 0) { printf("[camtest] streamon failed errno=%d\n", errno); ok = false; }
    printf("[camtest] mmap %dx %zu bytes: %s\n", nb, nb > 0 ? lens[0] : 0, ok ? "ok" : "FAIL");
    if (ok) {
        pollfd p = { fd, POLLIN, 0 };
        int pr = poll(&p, 1, 3000);
        bool pok = pr > 0 && (p.revents & POLLIN);
        printf("[camtest] poll %d revents=0x%x: %s\n", pr, p.revents, pok ? "ok" : "FAIL");
        ok = ok && pok;
        int fl = fcntl(fd, F_GETFL);
        if (fl >= 0) fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
        v4l2_buffer b;
        memset(&b, 0, sizeof(b));
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE; b.memory = V4L2_MEMORY_MMAP;
        uint32_t t0 = ms_now();
        int dr = dev_xioctl(fd, VIDIOC_DQBUF, &b);
        uint32_t dt = ms_now() - t0;
        size_t nz = 0;
        if (dr == 0 && b.index < (uint32_t)nb) {
            const uint8_t* d = (const uint8_t*)maps[b.index];
            for (size_t i = 0; i < 4096 && i < lens[b.index]; i++) if (d[i]) nz++;
        }
        bool dok = dr == 0 && b.bytesused > 0 && nz > 0;
        printf("[camtest] blocking dqbuf rc=%d bytesused=%u ms=%u nonzero=%zu: %s\n", dr, b.bytesused, dt, nz, dok ? "ok" : "FAIL");
        ok = ok && dok;
        if (dr == 0) dev_xioctl(fd, VIDIOC_QBUF, &b);
        int fd2 = open("/dev/video0", O_RDWR);
        if (fd2 < 0) {
            bool erupt = errno == EBUSY;
            printf("[camtest] second reader open errno=%d: %s\n", errno, erupt ? "EBUSY ok" : "FAIL");
            ok = ok && erupt;
        } else {
            v4l2_requestbuffers rb2;
            memset(&rb2, 0, sizeof(rb2));
            rb2.count = 4; rb2.type = V4L2_BUF_TYPE_VIDEO_CAPTURE; rb2.memory = V4L2_MEMORY_MMAP;
            int r2 = dev_xioctl(fd2, VIDIOC_REQBUFS, &rb2);
            bool erupt = r2 < 0 && errno == EBUSY;
            printf("[camtest] second reader reqbufs rc=%d errno=%d: %s\n", r2, errno, erupt ? "EBUSY ok" : "FAIL");
            ok = ok && erupt;
            close(fd2);
        }
        dev_xioctl(fd, VIDIOC_STREAMOFF, &type);
        for (int i = 0; i < nb; i++) if (maps[i] != MAP_FAILED) munmap(maps[i], lens[i]);
    }
    close(fd);
    printf("[camtest] %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}

// --selftest [seconds]: stream, take a photo, record, read the files back. prints one verdict
int selftest(int seconds) {
    // a just-started camera container may publish the node a moment later
    for (int i = 0; i < 100; i++) {
        if (access("/dev/video0", F_OK) == 0) break;
        usleep(100000);
    }
    if (!start_thread()) { printf("[camera-test] FAIL no thread\n"); return 1; }
    printf("[camera-test] opening (the kernel may ask for permission)\n");
    fflush(stdout);
    uint32_t t0 = ms_now();
    int state = 0, frames = 0;
    uint32_t seen = 0, live_ms = 0;
    bool recorded = false, photo_ok = false, video_ok = false;
    for (;;) {
        pollfd p = { g_note_pipe[0], POLLIN, 0 };
        if (poll(&p, 1, 100) > 0) drain(g_note_pipe[0]);
        uint32_t now = ms_now();
        pthread_mutex_lock(&g.lock);
        Phase ph = g.phase;
        Cam::Err err = g.err;
        if (g.frame_ms != seen) { seen = g.frame_ms; frames++; if (!live_ms) live_ms = now; }
        bool rec = g.recording;
        pthread_mutex_unlock(&g.lock);
        if (ph == P_ERROR) {
            printf("[camera-test] FAIL %s: %s\n", Cam::ErrTitle(err), Cam::ErrText(err));
            stop_thread();
            return 1;
        }
        if (live_ms && state == 0 && now - live_ms > 500) { ask(&g_want_photo); state = 1; live_ms = now; }
        else if (state == 1 && now - live_ms > 500) { ask(&g_want_rec); state = 2; live_ms = now; }
        else if (state == 2 && rec) recorded = true;
        // the app may have stopped by itself (memory, size): asking again would start a new one
        if (state == 2 && now - live_ms > (uint32_t)seconds * 1000u) { if (rec) ask(&g_want_rec); state = 3; live_ms = now; }
        if (state == 3 && !rec && now - live_ms > 500) break;
        if (now - t0 > 90000u) { printf("[camera-test] FAIL timed out, state=%d frames=%d\n", state, frames); stop_thread(); return 1; }
    }
    stop_thread();
    // the newest files in the save folder are the ones just written
    pthread_mutex_lock(&g.lock);
    char video[256];
    snprintf(video, sizeof(video), "%s", g.last_path);
    int pw = g.last.w, ph = g.last.h;
    pthread_mutex_unlock(&g.lock);
    photo_ok = pw > 0 && ph > 0;
    uint32_t count = 0;
    int fd = recorded ? open(video, O_RDONLY) : -1;
    if (fd >= 0) {
        struct stat st;
        if (fstat(fd, &st) == 0 && st.st_size > 48) {
            uint8_t* buf = (uint8_t*)malloc((size_t)st.st_size);
            size_t got = 0;
            while (buf && got < (size_t)st.st_size) {
                ssize_t r = read(fd, buf + got, (size_t)st.st_size - got);
                if (r <= 0) break;
                got += (size_t)r;
            }
            KVID::Header hdr;
            if (buf && got == (size_t)st.st_size && !memcmp(buf, "KVID", 4)) {
                memcpy(&hdr, buf, sizeof(hdr));
                if ((uint64_t)hdr.index_offset + (uint64_t)hdr.index_count * sizeof(KVID::IndexEntry) <= got && hdr.index_count) {
                    KVID::IndexEntry e;
                    memcpy(&e, buf + hdr.index_offset + (size_t)(hdr.index_count - 1) * sizeof(e), sizeof(e));
                    int w = 0, h = 0, comp = 0;
                    unsigned char* px = (uint64_t)e.offset + e.video_size <= got
                        ? stbi_load_from_memory(buf + e.offset, (int)e.video_size, &w, &h, &comp, 4) : nullptr;
                    video_ok = px && w == hdr.width && h == hdr.height;
                    if (px) stbi_image_free(px);
                    count = hdr.index_count;
                }
            }
            free(buf);
        }
        close(fd);
    }
    printf("[camera-test] frames=%d photo=%s video=%s (%u pictures) %s\n", frames, photo_ok ? "ok" : "bad",
           video_ok ? "ok" : "bad", count, video);
    printf("[camera-test] %s\n", photo_ok && video_ok ? "PASS" : "FAIL");
    return photo_ok && video_ok ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && !strcmp(argv[1], "--selftest")) {
        int s = argc > 2 ? atoi(argv[2]) : 3;
        return selftest(s < 1 ? 1 : s > 60 ? 60 : s);
    }
    if (argc > 1 && !strcmp(argv[1], "--devtest")) {
        return devtest(argc > 2 ? argv[2] : nullptr);
    }
    kui::WindowSpec s = { "Camera", "camera", 760, 520, 440, 320, -1, -1, true, true, C_BG, -1 };
    int rc = kui::Run(s, make_camera);
    stop_thread();
    return rc;
}
