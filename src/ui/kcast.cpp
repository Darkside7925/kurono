// kcast.cpp: kernel side of screen sharing: /dev/kcast, picker, capture, privacy masks.
#include "kcast_picker.h"
#include "workspaces.h"
#include "app_icons.h"
#include "../store/store_installed.h"   // proper names
#include "kcast.h"
#include "kcast_proto.h"
#include "../kernel/heap.h"
#include "../kernel/pmm.h"
#include "../fs/kvfs.h"
#include "../drivers/graphics.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../drivers/keyboard.h"
#include "../drivers/mouse.h"
#include "../drivers/cpu_detect.h"
#include "../proc/scheduler.h"
#include "../proc/smp.h"
#include "../proc/spinlock.h"
#include "../security/ksa.h"
#include "../linux/linux_syscall.h"
#include "../linux/ls_internal.h"
#include "../linux/uaccess.h"
#include "../linux/privacy.h"
#include "../system/screen_power.h"
#include "../system/input_manager.h"
#include "window_manager.h"
#include "lockscreen.h"
#include "modern_draw.h"
#include "font.h"

extern void LinuxSyscallKCastWake(uint32_t key);
namespace WaylandServer { int WindowPeerExe(int win_id, char* out, int cap); }

namespace KCast {
static void picker_finish(int status);
static bool picker_choose(int kind, int win_id);
namespace {

const int MAX_FILES = 16;
const int MAX_SESS = 8;
const int EV_N = 128;
const int MAX_MASK = 64;
const int MAX_PRIV = 64;
const int MAX_SENS = 32;
const int MAX_SENS_RECTS = 16;
const int MAX_PICK_SRC = 24;
const int MAX_DEFERRED_TH = 64;

struct KEventQ {
    KcastEvent ev[EV_N];
    int head, tail;
};

struct KFile {
    bool used;
    int refs;                   // fd references to this file handle.
    int stream_id;              // 0: the device handle; >0: one granted stream handle.
    int owner_file;             // device handle slot for a stream handle.
    int handle_refs;            // live stream handles referencing this device handle.
    bool main_closed;           // device handle closed, slot kept while handles live.
    uint32_t pid;
    char exe[64];
    KEventQ q;
};

struct Ring {
    uint64_t* pages;
    uint32_t npages;
    uint32_t bytes;
    uint32_t gen;
    uint32_t w, h, stride;
    uint32_t slot_bytes;
    uint32_t first_slot_off;
    uint32_t slots;
};

struct MaskSet {
    Rect r[MAX_MASK];
    int n;
    bool full;
};

enum { S_FREE = 0, S_PICKING, S_GRANTED, S_STREAMING };

struct Session {
    bool used;
    int state;
    volatile int stopping;
    volatile int preparing;
    volatile int ring_refs;
    uint32_t id;
    int file;
    uint32_t app_pid;
    uint32_t kinds, cursor;
    char app[64];
    uint32_t kind;
    int win_id;
    uint32_t out_w, out_h;
    Ring ring;
    uint8_t* scratch;
    uint32_t scratch_bytes;
    uint32_t scratch_pitch;
    uint32_t last_cap_fps;
    uint64_t last_cap_ms;
    uint32_t next_slot;
    uint32_t seq;
    uint32_t last_mask_hash;
    uint32_t last_paint_gen;
    bool have_frame;
    Rect pend[KCAST_MAX_RECTS];
    int npend;
    bool pend_full;
};

struct Thumb {
    uint32_t* px;
    int w, h, stride;
};

struct PickerState {
    volatile bool active;
    uint32_t id;
    AnswerFn cb;
    void* user;
    Request req;
    uint64_t open_ms;
    int selected;
    int focus;                  // -1 list, 0 share, 1 cancel
    int nsrc;
    Source src[MAX_PICK_SRC];
    Thumb th[MAX_PICK_SRC];
};

struct SensList {
    bool used;
    int win_id;
    int n;
    Rect r[MAX_SENS_RECTS];
};

struct PrivWin { bool used; int win_id; };

struct CapJob {
    volatile int state;         // 0 idle, 1 posted, 2 running
    uint32_t sid;
    Ring ring;
    const uint8_t* src;
    uint32_t src_pitch, src_w, src_h;
    int sx, sy;
    uint32_t out_w, out_h, stride;
    uint32_t hdr_page;          // not used, header is ring.pages[0]
    uint32_t slot;
    uint64_t seq;
    uint64_t t_ns;
    MaskSet masks;
    Rect damage[KCAST_MAX_RECTS];
    int ndamage;
    bool damage_full;
};

static KFile g_files[MAX_FILES];
static Session g_sess[MAX_SESS];
static PickerState g_pick;
static SensList g_sens[MAX_SENS];
static PrivWin g_priv[MAX_PRIV];
static CapJob g_job;
static Spinlock g_lock;
static uint32_t g_next_id = 1;
static uint32_t g_ring_gen = 1;
static volatile int g_streaming_i = 0;
static uint32_t g_pick_thumb_ms = 0;
static uint32_t g_cur_mask_win = -1;

static Thumb g_dead_th[MAX_DEFERRED_TH];
static int g_dead_th_n = 0;

static inline uint32_t align_up_u32(uint32_t v, uint32_t a) { return (v + a - 1u) & ~(a - 1u); }
static int slen_(const char* s) { int n = 0; while (s && s[n]) n++; return n; }
static bool seq_(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
static void scpy_(char* d, const char* s, int cap) {
    int i = 0;
    if (cap <= 0) return;
    if (s) while (s[i] && i < cap - 1) { d[i] = s[i]; i++; }
    d[i] = 0;
}
static const char* base_name(const char* p) {
    const char* b = p;
    for (const char* c = p; c && *c; c++) if (*c == '/') b = c + 1;
    return b ? b : "unknown";
}
static bool ieq_(const char* a, const char* b) {
    for (; *a && *b; a++, b++) {
        char x = *a >= 'A' && *a <= 'Z' ? (char)(*a + 32) : *a, y = *b >= 'A' && *b <= 'Z' ? (char)(*b + 32) : *b;
        if (x != y) return false;
    }
    return *a == *b;
}
// what people call a program: firefox -> Firefox, an app from the Store by its entry, else the file's name.
static const char* proper_name(const char* exe, StoreInstalled::Entry* e) {
    static const char* const known[][2] = {
        { "firefox", "Firefox" }, { "firefox-bin", "Firefox" }, { "firefox-esr", "Firefox" }, { "discord", "Discord" },
        { "chromium", "Chromium" }, { "chrome", "Chrome" }, { "obs", "OBS Studio" },
    };
    for (auto& k : known) if (ieq_(exe, k[0])) return k[1];
    if ((StoreInstalled::FindByDesktopId(exe, e) >= 0 || StoreInstalled::FindByPkg(-1, 0, exe, e) >= 0) && e->name[0]) return e->name;
    return exe;
}
static void clean_str(char* d, const char* s, int cap) {
    int i = 0;
    if (cap <= 0) return;
    if (s) for (; s[i] && i < cap - 1; i++) {
        unsigned char c = (unsigned char)s[i];
        d[i] = (c < 0x20 || c == 0x7f) ? '_' : (char)c;
    }
    d[i] = 0;
}

static bool is_kcastd_exe(const char* e) {
    return e && (seq_(e, "/usr/bin/kcastd") || seq_(e, "/system/bin/kcastd"));
}
static bool is_kcasttest_exe(const char* e) {
    return e && (seq_(e, "/usr/bin/kcasttest") || seq_(e, "/system/bin/kcasttest"));
}
static bool kcast_test_flag() {
    static int v = -1;
    if (v < 0) v = ls_boot_flag("kurono.kcasttest=1") ? 1 : 0;
    return v != 0;
}
static bool open_allowed(LinuxProcess* p) {
    if (!p || !p->task) return false;
    const char* e = p->task->exe_path;
    if (is_kcastd_exe(e)) return true;
    return kcast_test_flag() && is_kcasttest_exe(e);
}

static void wake_file(int file) {
    if (file >= 0 && file < MAX_FILES) LinuxSyscallKCastWake((uint32_t)file);
}

static bool push_ev_locked(int file, const KcastEvent& ev) {
    if (file < 0 || file >= MAX_FILES || !g_files[file].used) return false;
    KEventQ& q = g_files[file].q;
    int next = (q.tail + 1) % EV_N;
    if (next == q.head) {
        // full: drop the oldest frame event if one is waiting, else drop the oldest.
        int drop = q.head;
        for (int i = 0, idx = q.head; i < EV_N - 1; i++, idx = (idx + 1) % EV_N) {
            if (idx == q.tail) break;
            if (q.ev[idx].type == KCAST_EV_FRAME) { drop = idx; break; }
        }
        if (drop == q.head) q.head = (q.head + 1) % EV_N;
        else {
            int idx = drop;
            while (idx != q.tail) {
                int nx = (idx + 1) % EV_N;
                if (nx == q.tail) break;
                q.ev[idx] = q.ev[nx];
                idx = nx;
            }
            q.tail = idx;
        }
    }
    q.ev[q.tail] = ev;
    q.tail = next;
    return true;
}

static void push_ev(int file, const KcastEvent& ev) {
    if (file < 0 || file >= MAX_FILES) return;
    bool w = false;
    {
        SpinLockGuard g(g_lock);
        w = push_ev_locked(file, ev);
    }
    if (w) wake_file(file);
}

static void ev_answer(int file, uint32_t id, int status, uint32_t kind, uint32_t w, uint32_t h, uint32_t stride) {
    KcastEvent e;
    memset(&e, 0, sizeof(e));
    e.type = KCAST_EV_ANSWER; e.id = id; e.status = status;
    e.kind = kind; e.w = w; e.h = h; e.stride = stride;
    push_ev(file, e);
}
// a stream event goes to the device handle and to every handle made for that
// stream. frames go only to stream handles when any exist, so a service that
// does not read pictures is not woken for every frame.
static void push_stream_ev(int owner, const KcastEvent& ev) {
    if (owner < 0 || owner >= MAX_FILES) return;
    int wake[MAX_FILES];
    int nw = 0;
    {
        SpinLockGuard g(g_lock);
        if (!g_files[owner].used) return;
        bool has_handles = false;
        if (ev.type == KCAST_EV_FRAME) {
            for (int i = 0; i < MAX_FILES; i++) {
                KFile& h = g_files[i];
                if (h.used && h.stream_id != 0 && h.owner_file == owner &&
                    (uint32_t)h.stream_id == ev.id) {
                    has_handles = true;
                    break;
                }
            }
        }
        if (!(ev.type == KCAST_EV_FRAME && has_handles)) {
            if (push_ev_locked(owner, ev)) wake[nw++] = owner;
        }
        for (int i = 0; i < MAX_FILES; i++) {
            if (i == owner) continue;
            KFile& h = g_files[i];
            if (!h.used || h.stream_id == 0 || h.owner_file != owner) continue;
            if ((uint32_t)h.stream_id != ev.id) continue;
            if (push_ev_locked(i, ev)) wake[nw++] = i;
        }
    }
    for (int i = 0; i < nw; i++) wake_file(wake[i]);
}
static void ev_size(int file, uint32_t id, uint32_t kind, uint32_t w, uint32_t h, uint32_t stride) {
    KcastEvent e;
    memset(&e, 0, sizeof(e));
    e.type = KCAST_EV_SIZE; e.id = id; e.kind = kind; e.w = w; e.h = h; e.stride = stride;
    push_stream_ev(file, e);
}
static uint32_t g_cn[8];   // the counters of census()
static void ev_frame(int file, uint32_t id, uint32_t kind, uint32_t w, uint32_t h, uint32_t stride) {
    KcastEvent e;
    memset(&e, 0, sizeof(e));
    e.type = KCAST_EV_FRAME; e.id = id; e.status = 0; e.kind = kind; e.w = w; e.h = h; e.stride = stride;
    push_stream_ev(file, e);
}
static void ev_ended(int file, uint32_t id, uint32_t kind, uint32_t w, uint32_t h, uint32_t stride) {
    KcastEvent e;
    memset(&e, 0, sizeof(e));
    e.type = KCAST_EV_ENDED; e.id = id; e.kind = kind; e.w = w; e.h = h; e.stride = stride;
    push_stream_ev(file, e);
}


static uint8_t* page_virt(uint64_t phys) { return (uint8_t*)PMM::PhysToVirt(phys); }

static bool ring_alloc(Ring* r, uint32_t w, uint32_t h) {
    memset(r, 0, sizeof(*r));
    if (w == 0 || h == 0 || w > 16384 || h > 16384) return false;
    uint64_t stride64 = (uint64_t)w * 4u;
    uint64_t sb64 = stride64 * (uint64_t)h;
    if (sb64 == 0 || sb64 > (1ull << 30)) return false;
    r->w = w; r->h = h; r->stride = (uint32_t)stride64;
    r->slots = KCAST_SLOTS;
    r->first_slot_off = 4096u;
    r->slot_bytes = align_up_u32((uint32_t)sb64, 4096u);
    uint64_t total = (uint64_t)r->first_slot_off + (uint64_t)r->slots * (uint64_t)r->slot_bytes;
    if (total > (256ull << 20)) return false;    // four 4k pictures are 127 mb
    r->bytes = (uint32_t)total;
    r->npages = (uint32_t)((total + 4095u) / 4096u);
    r->pages = (uint64_t*)KernelHeap::Alloc((size_t)r->npages * sizeof(uint64_t));
    if (!r->pages) return false;
    for (uint32_t i = 0; i < r->npages; i++) {
        uint64_t f = PMM::AllocFrame();
        if (!f) {
            for (uint32_t k = 0; k < i; k++) PMM::FreeFrame(r->pages[k]);
            KernelHeap::Free(r->pages);
            memset(r, 0, sizeof(*r));
            return false;
        }
        r->pages[i] = f;
    }
    r->gen = ++g_ring_gen;
    KcastRing* hdr = (KcastRing*)page_virt(r->pages[0]);
    memset(hdr, 0, sizeof(KcastRing));
    hdr->version = KCAST_VERSION;
    hdr->slots = r->slots;
    hdr->w = r->w; hdr->h = r->h;
    hdr->stride = r->stride;
    hdr->slot_bytes = r->slot_bytes;
    hdr->first_slot_off = r->first_slot_off;
    hdr->gen = r->gen;
    hdr->newest = ~0u;
    hdr->reading = ~0u;
    return true;
}

static void ring_free(Ring* r) {
    if (!r) return;
    if (r->pages) {
        for (uint32_t i = 0; i < r->npages; i++) if (r->pages[i]) PMM::FreeFrame(r->pages[i]);
        KernelHeap::Free(r->pages);
    }
    memset(r, 0, sizeof(*r));
}

static KcastRing* ring_hdr(const Ring* r) {
    if (!r || !r->pages || r->npages == 0) return nullptr;
    return (KcastRing*)page_virt(r->pages[0]);
}

static uint32_t ring_pixel_off(const Ring* r, uint32_t slot) {
    return r->first_slot_off + slot * r->slot_bytes;
}

static void fast_copy_bytes(void* dst, const void* src, uint32_t n) {
    void* di = dst; const void* si = src; uint64_t cnt = n;
    __asm__ __volatile__("cld; rep movsb" : "+D"(di), "+S"(si), "+c"(cnt) :: "memory");
}
static void fast_fill32(void* dst, uint32_t color, uint32_t nwords) {
    void* di = dst; uint64_t cnt = nwords; uint32_t c = color;
    __asm__ __volatile__("cld; rep stosl" : "+D"(di), "+c"(cnt) : "a"(c) : "memory");
}

static void ring_write_seg(const Ring* r, uint32_t off, const uint8_t* src, uint32_t len) {
    while (len > 0) {
        uint32_t pg = off >> 12, po = off & 4095u;
        uint32_t n = 4096u - po;
        if (n > len) n = len;
        fast_copy_bytes(page_virt(r->pages[pg]) + po, src, n);
        off += n; src += n; len -= n;
    }
}

static void ring_fill_seg(const Ring* r, uint32_t off, uint32_t len, uint32_t color) {
    while (len > 0) {
        uint32_t pg = off >> 12, po = off & 4095u;
        uint32_t n = 4096u - po;
        if (n > len) n = len;
        uint8_t* dst = page_virt(r->pages[pg]) + po;
        if ((((uintptr_t)dst | n) & 3u) == 0) {
            fast_fill32(dst, color, n / 4u);
        } else {
            for (uint32_t i = 0; i < n; i += 4) {
                if (i + 4 <= n) *(uint32_t*)(dst + i) = color;
                else for (uint32_t k = i; k < n; k++) dst[k] = (uint8_t)(color >> ((k & 3u) * 8u));
            }
        }
        off += n; len -= n;
    }
}

static void ring_fill_rect(const Ring* r, uint32_t slot, int x, int y, int w, int h, uint32_t color) {
    if (!r || x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x < 0 || y < 0) return;
    if (x + w > (int)r->w) w = (int)r->w - x;
    if (y + h > (int)r->h) h = (int)r->h - y;
    if (w <= 0 || h <= 0) return;
    uint32_t base = ring_pixel_off(r, slot);
    for (int j = 0; j < h; j++) {
        uint32_t off = base + (uint32_t)(y + j) * r->stride + (uint32_t)x * 4u;
        ring_fill_seg(r, off, (uint32_t)w * 4u, color);
    }
}

// ---- sessions and files ----

static Session* find_session_locked(uint32_t id) {
    if (!id) return nullptr;
    for (int i = 0; i < MAX_SESS; i++) if (g_sess[i].used && g_sess[i].id == id) return &g_sess[i];
    return nullptr;
}
static bool file_owns_session_locked(int file, const Session* s) {
    if (!s || file < 0 || file >= MAX_FILES || !g_files[file].used) return false;
    const KFile& k = g_files[file];
    if (k.stream_id != 0)
        return k.owner_file == s->file && (uint32_t)k.stream_id == s->id;
    return s->file == file;
}
static Session* find_session_locked_by_file(uint32_t id, int file) {
    Session* s = find_session_locked(id);
    if (s && file_owns_session_locked(file, s)) return s;
    return nullptr;
}
static void clear_session_locked(Session* s) {
    if (!s) return;
    memset(s, 0, sizeof(*s));
    s->state = S_FREE;
}

static void free_scratch(uint8_t** p, uint32_t* bytes) {
    if (*p) {
        PMM::FreeBytes(*p, *bytes);
        *p = nullptr;
    }
    *bytes = 0;
}

static void wait_job_for(uint32_t sid) {
    int spins = 0;
    for (;;) {
        int st = __atomic_load_n(&g_job.state, __ATOMIC_ACQUIRE);
        if (st == 0 || (sid && g_job.sid != sid)) return;
        if (st == 1 && (spins & 1023) == 0) SMP::KickOneIdle();
        if (++spins > 200000 && st == 1) {
            ApJobService();
            spins = 0;
        }
        __asm__ __volatile__("pause" ::: "memory");
    }
}

static void stop_session(uint32_t id, bool notify, bool closing_file) {
    uint32_t file = 0, kind = 0, w = 0, h = 0, stride = 0;
    {
        SpinLockGuard g(g_lock);
        Session* s = find_session_locked(id);
        if (!s) return;
        s->stopping = 1;
    }
    wait_job_for(id);
    // wait for a concurrent prepare to leave.
    for (;;) {
        bool prep = false;
        {
            SpinLockGuard g(g_lock);
            Session* s = find_session_locked(id);
            if (!s) return;
            prep = s->preparing != 0;
        }
        if (!prep) break;
        __asm__ __volatile__("pause" ::: "memory");
    }
    for (;;) {
        int refs = 0;
        {
            SpinLockGuard g(g_lock);
            Session* s = find_session_locked(id);
            if (!s) return;
            refs = s->ring_refs;
        }
        if (!refs) break;
        __asm__ __volatile__("pause" ::: "memory");
    }
    Ring ring;
    memset(&ring, 0, sizeof(ring));
    uint8_t* scratch = nullptr;
    uint32_t scratch_bytes = 0;
    bool was_stream = false;
    {
        SpinLockGuard g(g_lock);
        Session* s = find_session_locked(id);
        if (!s) return;
        was_stream = (s->state == S_STREAMING);
        if (was_stream) {
            ring = s->ring;
            memset(&s->ring, 0, sizeof(s->ring));
            scratch = s->scratch;
            scratch_bytes = s->scratch_bytes;
            s->scratch = nullptr; s->scratch_bytes = 0;
            file = (uint32_t)s->file; kind = s->kind; w = s->out_w; h = s->out_h; stride = s->ring.stride;
            // stride was cleared with ring copy: use ring.stride.
            stride = ring.stride;
        } else {
            file = (uint32_t)s->file; kind = s->kind; w = s->out_w; h = s->out_h; stride = s->ring.stride;
        }
        clear_session_locked(s);
        if (was_stream) __atomic_sub_fetch(&g_streaming_i, 1, __ATOMIC_SEQ_CST);
    }
    ring_free(&ring);
    free_scratch(&scratch, &scratch_bytes);
    if (notify && was_stream && !closing_file && file < MAX_FILES) {
        ev_ended((int)file, id, kind, w, h, stride);
    }
    Graphics::RequestFullRepaint();
}

static void stop_all_streams(bool notify) {
    uint32_t ids[MAX_SESS];
    int n = 0;
    {
        SpinLockGuard g(g_lock);
        for (int i = 0; i < MAX_SESS; i++)
            if (g_sess[i].used && g_sess[i].state == S_STREAMING && !g_sess[i].stopping)
                ids[n++] = g_sess[i].id;
    }
    for (int i = 0; i < n; i++) stop_session(ids[i], notify, false);
}

static void stop_picker_for_file(int file) {
    // only one picker exists; cancel it if it belongs to this file.
    bool mine = false;
    {
        SpinLockGuard g(g_lock);
        if (g_pick.active) {
            Session* s = find_session_locked(g_pick.id);
            if (s && s->file == file) mine = true;
        }
    }
    if (mine) {
        // mark the session as closing so its answer is not delivered into a dead file.
        SpinLockGuard g(g_lock);
        Session* s = find_session_locked(g_pick.id);
        if (s) s->file = -1;
    }
    if (mine) picker_finish(2);
}

static void close_main_last(int slot) {
    uint32_t pid = 0;
    char exe[64];
    int hcount = 0;
    exe[0] = 0;
    {
        SpinLockGuard g(g_lock);
        if (slot < 0 || slot >= MAX_FILES || !g_files[slot].used) return;
        if (g_files[slot].stream_id != 0 || g_files[slot].main_closed) return;
        g_files[slot].main_closed = true;
        pid = g_files[slot].pid;
        scpy_(exe, g_files[slot].exe, sizeof(exe));
        hcount = g_files[slot].handle_refs;
    }
    stop_picker_for_file(slot);
    uint32_t ids[MAX_SESS];
    int n = 0;
    {
        SpinLockGuard g(g_lock);
        for (int i = 0; i < MAX_SESS; i++)
            if (g_sess[i].used && g_sess[i].file == slot) ids[n++] = g_sess[i].id;
    }
    for (int i = 0; i < n; i++) stop_session(ids[i], hcount > 0, false);
    {
        SpinLockGuard g(g_lock);
        if (slot >= 0 && slot < MAX_FILES && g_files[slot].used && g_files[slot].stream_id == 0) {
            if (hcount == 0 && g_files[slot].handle_refs == 0 && g_files[slot].refs == 0)
                memset(&g_files[slot], 0, sizeof(KFile));
            else
                g_files[slot].q.head = g_files[slot].q.tail = 0;
        }
    }
    SerialLogger::Log("[kcast] session end pid=");
    SerialLogger::LogDec((int)pid);
    SerialLogger::Log(" exe=");
    SerialLogger::Log(exe);
    SerialLogger::Log("\r\n");
}

}  // namespace

int OpenFile(LinuxProcess* p) {
    if (!open_allowed(p)) return -13;   // EACCES
    int slot = -1;
    {
        SpinLockGuard g(g_lock);
        for (int i = 0; i < MAX_FILES; i++) if (!g_files[i].used) { slot = i; break; }
    }
    if (slot < 0) return -24;
    uint32_t pid = p->pid;
    char exe[64];
    scpy_(exe, p->task && p->task->exe_path[0] ? p->task->exe_path : p->name, sizeof(exe));
    {
        SpinLockGuard g(g_lock);
        memset(&g_files[slot], 0, sizeof(KFile));
        g_files[slot].used = true;
        g_files[slot].refs = 1;
        g_files[slot].stream_id = 0;
        g_files[slot].owner_file = slot;
        g_files[slot].pid = pid;
        scpy_(g_files[slot].exe, exe, sizeof(g_files[slot].exe));
    }
    SerialLogger::Log("[kcast] session start pid=");
    SerialLogger::LogDec((int)pid);
    SerialLogger::Log(" exe=");
    SerialLogger::Log(exe);
    SerialLogger::Log("\r\n");
    return slot;
}

void Retain(const LinuxFd* f) {
    if (!f || f->type != LFD_KCAST) return;
    int slot = f->backend_fd;
    if (slot < 0 || slot >= MAX_FILES) return;
    SpinLockGuard g(g_lock);
    if (g_files[slot].used) g_files[slot].refs++;
}

void Close(const LinuxFd* f) {
    if (!f || f->type != LFD_KCAST) return;
    int slot = f->backend_fd;
    if (slot < 0 || slot >= MAX_FILES) return;
    int main_close = -1;
    int final_main = -1;
    uint32_t stop_id = 0;
    bool handle_gone = false;
    bool stop_stream = false;
    {
        SpinLockGuard g(g_lock);
        if (!g_files[slot].used) return;
        if (g_files[slot].refs > 0) g_files[slot].refs--;
        if (g_files[slot].refs != 0) return;
        if (g_files[slot].stream_id != 0) {
            int owner = g_files[slot].owner_file;
            uint32_t sid = (uint32_t)g_files[slot].stream_id;
            memset(&g_files[slot], 0, sizeof(KFile));
            handle_gone = true;
            bool other = false;
            for (int i = 0; i < MAX_FILES; i++) {
                KFile& h = g_files[i];
                if (h.used && h.stream_id != 0 && h.owner_file == owner &&
                    (uint32_t)h.stream_id == sid) { other = true; break; }
            }
            if (!other) {
                Session* s = find_session_locked(sid);
                if (s && s->file == owner) {
                    if (s->state == S_STREAMING) { stop_id = sid; stop_stream = true; }
                    else if (s->state == S_GRANTED || s->state == S_PICKING) clear_session_locked(s);
                }
            }
            if (owner >= 0 && owner < MAX_FILES && g_files[owner].used &&
                g_files[owner].stream_id == 0) {
                if (g_files[owner].handle_refs > 0) g_files[owner].handle_refs--;
                if (g_files[owner].refs == 0 && g_files[owner].handle_refs == 0)
                    final_main = owner;
            }
        } else {
            main_close = slot;
        }
    }
    if (handle_gone && stop_stream) stop_session(stop_id, true, false);
    if (final_main >= 0) {
        SpinLockGuard g(g_lock);
        if (g_files[final_main].used && g_files[final_main].stream_id == 0 &&
            g_files[final_main].refs == 0 && g_files[final_main].handle_refs == 0)
            memset(&g_files[final_main], 0, sizeof(KFile));
    }
    if (main_close >= 0) close_main_last(main_close);
}

// ---- app lookup and source list ----

static LinuxProcess* find_lp_pid(uint32_t pid) {
    if (!pid) return nullptr;
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* q = LinuxSyscall::GetProcess(i);
        if (q && q->active && !q->exited && q->pid == pid) return q;
    }
    return nullptr;
}

static void lookup_app(uint32_t pid, char* out, int cap) {
    out[0] = 0;
    LinuxProcess* p = find_lp_pid(pid);
    if (!p) { scpy_(out, "unknown", cap); return; }
    Privacy::Who who;
    if (Privacy::Describe(p, &who) && who.prog[0]) {
        StoreInstalled::Entry e;
        clean_str(out, proper_name(base_name(who.prog), &e), cap);
        return;
    }
    const char* e = (p->task && p->task->exe_path[0]) ? p->task->exe_path : p->name;
    clean_str(out, e, cap);
    if (!out[0]) scpy_(out, "unknown", cap);
}

static void window_title(Window* w, char* out, int cap) {
    if (w && w->title[0]) clean_str(out, w->title, cap);
    else scpy_(out, "Window", cap);
}

static void window_app(Window* w, char* out, int cap) {
    char exe[128];
    if (w && WaylandServer::WindowPeerExe(w->id, exe, sizeof(exe)) > 0 && exe[0]) {
        StoreInstalled::Entry e;
        clean_str(out, proper_name(base_name(exe), &e), cap);
        return;
    }
    scpy_(out, "Kurono", cap);
}

static int build_sources(Source* out, int maxn) {
    int n = 0;
    int sw = Graphics::GetWidth(), sh = Graphics::GetHeight();
    if (sw < 1) sw = 1;
    if (sh < 1) sh = 1;
    if (n < maxn) {
        Source& s = out[n++];
        memset(&s, 0, sizeof(s));
        s.kind = KCAST_SCREEN; s.window_id = 0;
        scpy_(s.title, "Screen", sizeof(s.title));
        scpy_(s.app, "Kurono", sizeof(s.app));
        s.x = 0; s.y = 0; s.w = sw; s.h = sh;
    }
    Window* ws = WindowManager::GetWindows();
    for (int i = 0; ws && i < WM_MAX_WINDOWS && n < maxn; i++) {
        Window* w = &ws[i];
        if (w->state == WIN_CLOSED || w->state == WIN_MINIMIZED) continue;
        if (w->content_w <= 0 || w->content_h <= 0) continue;
        Source& s = out[n++];
        memset(&s, 0, sizeof(s));
        s.kind = KCAST_WINDOW;
        s.window_id = w->id;
        window_title(w, s.title, sizeof(s.title));
        window_app(w, s.app, sizeof(s.app));
        s.x = w->content_x; s.y = w->content_y;
        s.w = w->content_w; s.h = w->content_h;
    }
    return n;
}

static void free_thumb(Thumb* t) {
    if (t && t->px) { KernelHeap::Free(t->px); t->px = nullptr; }
    if (t) { t->w = 0; t->h = 0; t->stride = 0; }
}

static void defer_free_thumb(const Thumb& t) {
    if (!t.px) return;
    bool drop = false;
    {
        SpinLockGuard g(g_lock);
        if (g_dead_th_n < MAX_DEFERRED_TH) g_dead_th[g_dead_th_n++] = t;
        else drop = true;
    }
    if (drop) KernelHeap::Free(t.px);
}

static void reap_deferred_thumbs() {
    Thumb tmp[MAX_DEFERRED_TH];
    int n = 0;
    {
        SpinLockGuard g(g_lock);
        n = g_dead_th_n;
        for (int i = 0; i < n; i++) tmp[i] = g_dead_th[i];
        g_dead_th_n = 0;
    }
    for (int i = 0; i < n; i++) if (tmp[i].px) KernelHeap::Free(tmp[i].px);
}

static uint32_t mask_hash(const MaskSet& m) {
    uint32_t h = 2166136261u;
    h ^= m.full ? 1u : 0u; h *= 16777619u;
    h ^= (uint32_t)m.n; h *= 16777619u;
    for (int i = 0; i < m.n; i++) {
        uint32_t v[4] = { (uint32_t)m.r[i].x, (uint32_t)m.r[i].y, (uint32_t)m.r[i].w, (uint32_t)m.r[i].h };
        for (int k = 0; k < 4; k++) { h ^= v[k]; h *= 16777619u; }
    }
    return h ? h : 1;
}

static void mask_add(MaskSet* m, int x, int y, int w, int h, int cw, int ch) {
    if (m->full) return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x < 0 || y < 0) return;
    if (cw > 0 && x + w > cw) w = cw - x;
    if (ch > 0 && y + h > ch) h = ch - y;
    if (w <= 0 || h <= 0) return;
    if (m->n >= MAX_MASK) { m->full = true; return; }
    m->r[m->n++] = Rect{x, y, w, h};
}

static bool is_private_locked(int win_id) {
    for (int i = 0; i < MAX_PRIV; i++) if (g_priv[i].used && g_priv[i].win_id == win_id) return true;
    return false;
}

static void build_masks(const Session& s, Window* wsrc, MaskSet* m) {
    memset(m, 0, sizeof(*m));
    if (LockScreen::IsUp() || ScreenPower::IsOff() || KSA::ModalActive() || KSA::SecureDesktopActive() ||
        PickerActive() || KCastPicker::IsOpen()) {   // nobody sees the picker, nor what floats in it: a flat picture
        m->full = true;
        return;
    }
    if (s.kind == KCAST_WINDOW) {
        if (!wsrc || wsrc->state == WIN_CLOSED) { m->full = true; return; }
        {
            SpinLockGuard g(g_lock);
            if (is_private_locked(wsrc->id)) { m->full = true; return; }
        }
        for (int i = 0; i < MAX_SENS; i++) {
            SensList& sl = g_sens[i];
            if (!sl.used || sl.win_id != wsrc->id) continue;
            for (int k = 0; k < sl.n; k++) {
                Rect r = sl.r[k];
                mask_add(m, r.x, r.y, r.w, r.h, (int)s.out_w, (int)s.out_h);
            }
        }
        return;
    }
    Window* ws = WindowManager::GetWindows();
    for (int i = 0; ws && i < WM_MAX_WINDOWS; i++) {
        Window* w = &ws[i];
        if (w->state == WIN_CLOSED || w->state == WIN_MINIMIZED) continue;
        bool priv = false;
        {
            SpinLockGuard g(g_lock);
            priv = is_private_locked(w->id);
        }
        if (priv) mask_add(m, w->x, w->y, w->w, w->h, (int)s.out_w, (int)s.out_h);
    }
    for (int i = 0; i < MAX_SENS; i++) {
        SensList& sl = g_sens[i];
        if (!sl.used) continue;
        Window* w = WindowManager::GetWindow(sl.win_id);
        if (!w || w->state == WIN_CLOSED || w->state == WIN_MINIMIZED) continue;
        for (int k = 0; k < sl.n; k++) {
            Rect r = sl.r[k];
            mask_add(m, w->content_x + r.x, w->content_y + r.y, r.w, r.h,
                     (int)s.out_w, (int)s.out_h);
        }
    }
}

// ---- picker ----

static void picker_thumbs_update(bool force);
static bool g_pick_shown = false;      // the real picker (kcast_picker.cpp) is up for this request
static bool picker_choose(int kind, int win_id) {
    SpinLockGuard g(g_lock);
    if (!g_pick.active) return false;
    for (int i = 0; i < g_pick.nsrc; i++)
        if ((int)g_pick.src[i].kind == kind && (kind == KCAST_SCREEN || g_pick.src[i].window_id == win_id)) { g_pick.selected = i; return true; }
    return false;
}
static void picker_answer(void*, bool ok, int why, int kind, int id, bool cursor) {
    (void)cursor;
    picker_finish(ok && picker_choose(kind, id) ? 0 : why == 2 ? 2 : 1);
}
// hands the question to the picker, from the desktop's own frame. the windows go front to back.
static void picker_show() {
    static KCastPicker::Request r;
    {
        SpinLockGuard g(g_lock);
        if (!g_pick.active || g_pick_shown) return;
        g_pick_shown = true;
        g_pick.nsrc = build_sources(g_pick.src, MAX_PICK_SRC);
        scpy_(r.app, g_pick.req.app, sizeof(r.app));
        r.cursor_choice = false; r.n = 0;
        int order[WM_MAX_WINDOWS], on = Workspaces::WindowsOn(Workspaces::Current(), order, WM_MAX_WINDOWS);
        auto add = [&](const Source& s, bool here) {
            if (r.n >= KCastPicker::MAX_SOURCES || !(g_pick.req.kinds & s.kind)) return;
            KCastPicker::Source& o = r.src[r.n++]; Window* w = s.kind == KCAST_WINDOW ? WindowManager::GetWindow(s.window_id) : nullptr;
            o.kind = (int)s.kind; o.id = s.window_id; o.icon = w ? (w->app_icon >= 0 ? w->app_icon : AppIcons::IdForName(w->title)) : -1;
            o.x = w ? w->x : 0; o.y = w ? w->y : 0; o.w = w ? w->w : s.w; o.h = w ? w->h : s.h; o.on_desk = here;
            scpy_(o.name, w ? (s.title[0] ? s.title : s.app) : "Whole screen", sizeof(o.name));
        };
        for (int k = on - 1; k >= 0; k--) for (int i = 0; i < g_pick.nsrc; i++) if (g_pick.src[i].kind == KCAST_WINDOW && g_pick.src[i].window_id == order[k]) add(g_pick.src[i], true);
        for (int i = 0; i < g_pick.nsrc; i++) {
            bool seen = g_pick.src[i].kind != KCAST_WINDOW;
            for (int k = 0; k < on; k++) if (g_pick.src[i].window_id == order[k]) seen = true;
            if (!seen) add(g_pick.src[i], false);
        }
        for (int i = 0; i < g_pick.nsrc; i++) if (g_pick.src[i].kind == KCAST_SCREEN) add(g_pick.src[i], true);
        // the icon the program's own window carries, else the one that goes with its name
        r.app_icon = AppIcons::IdForName(r.app);
        for (int i = 0; i < g_pick.nsrc; i++) {
            Window* w = g_pick.src[i].kind == KCAST_WINDOW ? WindowManager::GetWindow(g_pick.src[i].window_id) : nullptr;
            if (w && w->app_icon >= 0 && ieq_(g_pick.src[i].app, r.app)) { r.app_icon = w->app_icon; break; }
        }
    }
    if (r.n <= 0 || !KCastPicker::Open(r, nullptr, picker_answer, nullptr)) picker_finish(2);
}
static void picker_finish(int status) {
    AnswerFn cb = nullptr; void* user = nullptr; uint32_t id = 0;
    Source chosen; bool has = false; int status_out = status;
    Thumb old[MAX_PICK_SRC];
    int nold = 0;
    memset(&chosen, 0, sizeof(chosen));
    {
        SpinLockGuard g(g_lock);
        if (!g_pick.active) return;
        if (status == 0) {
            if (g_pick.selected >= 0 && g_pick.selected < g_pick.nsrc) {
                chosen = g_pick.src[g_pick.selected];
                has = true;
            } else {
                status_out = 1;
            }
        }
        cb = g_pick.cb; user = g_pick.user; id = g_pick.id;
        for (int i = 0; i < g_pick.nsrc && i < MAX_PICK_SRC; i++) old[nold++] = g_pick.th[i];
        g_pick.nsrc = 0;
        g_pick.selected = 0; g_pick.focus = -1;
        g_pick.cb = nullptr; g_pick.user = nullptr;
        g_pick_shown = false;
        __atomic_store_n(&g_pick.active, false, __ATOMIC_RELEASE);
    }
    for (int i = 0; i < nold; i++) defer_free_thumb(old[i]);
    if (cb) cb(user, id, status_out, has ? &chosen : nullptr);
    Graphics::RequestFullRepaint();
}

namespace Picker {

void Open(const Request& req, AnswerFn cb, void* user) {
    SpinLockGuard g(g_lock);
    if (g_pick.active) return;
    g_pick.id = req.id;
    g_pick.cb = cb;
    g_pick.user = user;
    g_pick.req = req;
    g_pick.open_ms = Timer::GetRealMs64();
    g_pick.selected = 0;
    g_pick.focus = -1;
    g_pick.nsrc = 0;
    for (int i = 0; i < MAX_PICK_SRC; i++) memset(&g_pick.th[i], 0, sizeof(Thumb));
    __atomic_store_n(&g_pick.active, true, __ATOMIC_RELEASE);
    g_pick_thumb_ms = 0;
    Graphics::RequestFullRepaint();
}

bool Active() { return __atomic_load_n(&g_pick.active, __ATOMIC_ACQUIRE); }

void Close(int status) {
    if (Active()) { picker_finish(status); KCastPicker::Cancel(); }
}

int SourceCount() {
    SpinLockGuard g(g_lock);
    return g_pick.active ? g_pick.nsrc : 0;
}
bool SourceAt(int i, Source* out) {
    if (!out) return false;
    SpinLockGuard g(g_lock);
    if (!g_pick.active || i < 0 || i >= g_pick.nsrc) return false;
    *out = g_pick.src[i];
    return true;
}
const uint32_t* Thumbnail(int i, int* w, int* h, int* stride) {
    SpinLockGuard g(g_lock);
    if (!g_pick.active || i < 0 || i >= g_pick.nsrc) return nullptr;
    if (w) *w = g_pick.th[i].w;
    if (h) *h = g_pick.th[i].h;
    if (stride) *stride = g_pick.th[i].stride;
    return g_pick.th[i].px;
}

}  // namespace Picker

bool PickerActive() { return __atomic_load_n(&g_pick.active, __ATOMIC_ACQUIRE); }

static void picker_thumbs_update(bool force) {
    if (!PickerActive()) return;
    uint32_t now = Timer::GetRealMs();
    if (!force && g_pick_thumb_ms && (uint32_t)(now - g_pick_thumb_ms) < 200u) return;
    g_pick_thumb_ms = now;
    uint8_t* bb = Graphics::GetBackBuffer();
    int sw = Graphics::GetWidth(), sh = Graphics::GetHeight();
    uint32_t pitch = Graphics::GetPitch();
    if (!bb || sw <= 0 || sh <= 0 || Graphics::GetBpp() != 32) return;
    Source newsrc[MAX_PICK_SRC];
    int n = build_sources(newsrc, MAX_PICK_SRC);
    Thumb newth[MAX_PICK_SRC];
    for (int i = 0; i < MAX_PICK_SRC; i++) memset(&newth[i], 0, sizeof(Thumb));
    for (int i = 0; i < n; i++) {
        Source& s = newsrc[i];
        int sx = s.x, sy = s.y, cw = s.w, ch = s.h;
        if (sx < 0) { cw += sx; sx = 0; }
        if (sy < 0) { ch += sy; sy = 0; }
        if (sx + cw > sw) cw = sw - sx;
        if (sy + ch > sh) ch = sh - sy;
        if (cw <= 0 || ch <= 0) continue;
        int tw = cw < THUMB_MAX_W ? cw : THUMB_MAX_W;
        if (tw < 1) tw = 1;
        int th = (int)((long long)ch * tw / cw);
        if (th < 1) th = 1;
        if (th > THUMB_MAX_W) th = THUMB_MAX_W;
        uint32_t* px = (uint32_t*)KernelHeap::Alloc((size_t)tw * (size_t)th * 4u);
        if (!px) continue;
        for (int y = 0; y < th; y++) {
            int yy = sy + (int)((long long)y * ch / th);
            if (yy < 0) yy = 0;
            if (yy >= sh) yy = sh - 1;
            const uint32_t* row = (const uint32_t*)(bb + (size_t)yy * pitch);
            uint32_t* dst = px + (size_t)y * tw;
            for (int x = 0; x < tw; x++) {
                int xx = sx + (int)((long long)x * cw / tw);
                if (xx < 0) xx = 0;
                if (xx >= sw) xx = sw - 1;
                uint32_t v = row[xx];
                dst[x] = v | 0xFF000000u;
            }
        }
        newth[i].px = px;
        newth[i].w = tw; newth[i].h = th; newth[i].stride = tw;
    }
    Thumb old[MAX_PICK_SRC];
    int nold = 0;
    int sel = 0;
    {
        SpinLockGuard g(g_lock);
        if (!g_pick.active) {
            for (int i = 0; i < n; i++) defer_free_thumb(newth[i]);
            return;
        }
        int oldsel = g_pick.selected;
        uint32_t old_kind = 0; int old_win = -1;
        if (oldsel >= 0 && oldsel < g_pick.nsrc) {
            old_kind = g_pick.src[oldsel].kind;
            old_win = g_pick.src[oldsel].window_id;
        }
        for (int i = 0; i < g_pick.nsrc && i < MAX_PICK_SRC; i++) old[nold++] = g_pick.th[i];
        for (int i = 0; i < MAX_PICK_SRC; i++) g_pick.th[i] = Thumb{nullptr, 0, 0, 0};
        g_pick.nsrc = n;
        for (int i = 0; i < n; i++) { g_pick.src[i] = newsrc[i]; g_pick.th[i] = newth[i]; }
        sel = 0;
        for (int i = 0; i < n; i++) {
            if (newsrc[i].kind == old_kind && newsrc[i].window_id == old_win) { sel = i; break; }
        }
        if (sel >= n) sel = n ? n - 1 : 0;
        g_pick.selected = sel;
        if (g_pick.focus < -1 || g_pick.focus > 1) g_pick.focus = -1;
    }
    for (int i = 0; i < nold; i++) defer_free_thumb(old[i]);
}

// ---- picker geometry and drawing ----

struct PickGeo {
    int x, y, w, h;
    int row_h, list_y, list_h, rows;
    int btn_y, btn_w, btn_h, share_x, cancel_x;
};

static PickGeo picker_geo(int nsrc) {
    PickGeo g;
    int W = Graphics::GetWidth(), H = Graphics::GetHeight();
    g.w = W - 80; if (g.w > 760) g.w = 760; if (g.w < 320) g.w = W - 20;
    g.h = H - 80; if (g.h > 580) g.h = 580; if (g.h < 300) g.h = H - 20;
    g.x = (W - g.w) / 2; if (g.x < 0) g.x = 0;
    g.y = (H - g.h) / 2; if (g.y < 0) g.y = 0;
    g.row_h = 68;
    g.list_y = g.y + 78;
    g.btn_h = 36; g.btn_y = g.y + g.h - g.btn_h - 16;
    g.list_h = g.btn_y - 12 - g.list_y;
    if (g.list_h < g.row_h) g.list_h = g.row_h;
    g.rows = g.list_h / g.row_h;
    if (g.rows < 1) g.rows = 1;
    g.btn_w = 112;
    g.share_x = g.x + g.w - 16 - g.btn_w;
    g.cancel_x = g.share_x - 10 - g.btn_w;
    (void)nsrc;
    return g;
}

static void picker_scroll_for(int selected, int rows, int nsrc, int* scroll) {
    if (!scroll) return;
    int n = nsrc ? nsrc : 1;
    if (selected < *scroll) *scroll = selected;
    if (selected >= *scroll + rows) *scroll = selected - rows + 1;
    if (*scroll < 0) *scroll = 0;
    if (*scroll > n - rows) *scroll = n - rows;
    if (*scroll < 0) *scroll = 0;
}
static int g_pick_scroll = 0;

static void draw_thumb_fit(const Thumb& t, int x, int y, int w, int h) {
    uint8_t* bb = Graphics::GetBackBuffer();
    if (!bb || Graphics::GetBpp() != 32) return;
    int sw = Graphics::GetWidth(), sh = Graphics::GetHeight();
    uint32_t pitch = Graphics::GetPitch();
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > sw) w = sw - x;
    if (y + h > sh) h = sh - y;
    if (w <= 0 || h <= 0) return;
    uint32_t bg = 0xFF111118u;
    for (int j = 0; j < h; j++) {
        uint32_t* row = (uint32_t*)(bb + (size_t)(y + j) * pitch + (size_t)x * 4u);
        for (int i = 0; i < w; i++) row[i] = bg;
    }
    if (!t.px || t.w <= 0 || t.h <= 0) return;
    int dw = w, dh = (int)((long long)t.h * w / t.w);
    if (dh > h) { dh = h; dw = (int)((long long)t.w * h / t.h); }
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    int ox = x + (w - dw) / 2, oy = y + (h - dh) / 2;
    for (int j = 0; j < dh; j++) {
        int sy = (int)((long long)j * t.h / dh);
        if (sy >= t.h) sy = t.h - 1;
        const uint32_t* srow = t.px + (size_t)sy * t.stride;
        uint32_t* drow = (uint32_t*)(bb + (size_t)(oy + j) * pitch + (size_t)ox * 4u);
        for (int i = 0; i < dw; i++) {
            int sx = (int)((long long)i * t.w / dw);
            if (sx >= t.w) sx = t.w - 1;
            drow[i] = srow[sx] | 0xFF000000u;
        }
    }
}

static void draw_picker() {
    if (!PickerActive()) return;
    Source src[MAX_PICK_SRC];
    Thumb th[MAX_PICK_SRC];
    int n = 0, sel = 0, focus = -1;
    char app[64];
    uint32_t when = 0;
    {
        SpinLockGuard g(g_lock);
        if (!g_pick.active) return;
        n = g_pick.nsrc;
        if (n > MAX_PICK_SRC) n = MAX_PICK_SRC;
        for (int i = 0; i < n; i++) { src[i] = g_pick.src[i]; th[i] = g_pick.th[i]; }
        sel = g_pick.selected; focus = g_pick.focus;
        scpy_(app, g_pick.req.app, sizeof(app));
        when = (uint32_t)(g_pick.open_ms / 1000ull);
    }
    const MDraw::Palette& P = MDraw::Pal();
    int W = Graphics::GetWidth(), H = Graphics::GetHeight();
    PickGeo g = picker_geo(n);
    Graphics::FillRectAlpha(0, 0, W, H, 120, 0xFF000000);
    MDraw::Shadow(g.x, g.y, g.w, g.h, 16, 28, 12, P.dark ? 160 : 80);
    MDraw::RoundRect(g.x, g.y, g.w, g.h, 16, P.panel, P.panel2, 252);
    char head[160];
    int p = 0;
    auto ap = [&](const char* s) { while (s && *s && p < (int)sizeof(head) - 1) head[p++] = *s++; };
    ap("Share your screen with "); ap(app[0] ? app : "a program"); head[p] = 0;
    FontTTF::DrawText(g.x + 24, g.y + 18, 18.0f, head, P.text, true);
    FontTTF::DrawText(g.x + 24, g.y + 46, 12.5f, "Choose a screen or one window. Esc = Cancel.", P.text2);
    picker_scroll_for(sel, g.rows, n, &g_pick_scroll);
    int mx = Mouse::mx, my = Mouse::my;
    for (int r = 0; r < g.rows; r++) {
        int idx = g_pick_scroll + r;
        if (idx >= n) break;
        int ry = g.list_y + r * g.row_h;
        bool hov = mx >= g.x + 14 && mx < g.x + g.w - 14 && my >= ry && my < ry + g.row_h - 6;
        if (idx == sel) MDraw::RoundRect(g.x + 14, ry, g.w - 28, g.row_h - 6, 10, P.hover, P.hover, 255);
        else if (hov) MDraw::RoundRect(g.x + 14, ry, g.w - 28, g.row_h - 6, 10, P.panel2, P.panel2, 180);
        draw_thumb_fit(th[idx], g.x + 24, ry + 5, 112, g.row_h - 16);
        char info[160];
        int q = 0;
        auto ai = [&](const char* s) { while (s && *s && q < (int)sizeof(info) - 1) info[q++] = *s++; };
        ai(src[idx].title); info[q] = 0;
        FontTTF::DrawText(g.x + 150, ry + 8, 15.0f, info, P.text, true);
        q = 0;
        ai(src[idx].app); ai("  "); ai(src[idx].kind == KCAST_SCREEN ? "Screen " : "Window ");
        char num[16]; int nn = 0; int v = src[idx].w;
        if (!v) num[nn++] = '0'; while (v > 0 && nn < 10) { num[nn++] = (char)('0' + v % 10); v /= 10; }
        num[nn] = 0; for (int k = nn - 1; k >= 0; k--) if (q < (int)sizeof(info) - 1) info[q++] = num[k];
        ai("x"); v = src[idx].h; nn = 0; if (!v) num[nn++] = '0';
        while (v > 0 && nn < 10) { num[nn++] = (char)('0' + v % 10); v /= 10; }
        num[nn] = 0; for (int k = nn - 1; k >= 0; k--) if (q < (int)sizeof(info) - 1) info[q++] = num[k];
        info[q] = 0;
        FontTTF::DrawText(g.x + 150, ry + 32, 12.0f, info, P.text2);
        if (idx == sel) MDraw::RoundOutline(g.x + 14, ry, g.w - 28, g.row_h - 6, 10, P.accent, 180);
    }
    // share and cancel buttons.
    bool share_hot = mx >= g.share_x && mx < g.share_x + g.btn_w && my >= g.btn_y && my < g.btn_y + g.btn_h;
    bool cancel_hot = mx >= g.cancel_x && mx < g.cancel_x + g.btn_w && my >= g.btn_y && my < g.btn_y + g.btn_h;
    MDraw::RoundRect(g.cancel_x, g.btn_y, g.btn_w, g.btn_h, 10, P.panel2, P.panel2, 255);
    if (focus == 1) MDraw::RoundOutline(g.cancel_x - 2, g.btn_y - 2, g.btn_w + 4, g.btn_h + 4, 12, P.accent, 255);
    FontTTF::DrawText(g.cancel_x + (g.btn_w - FontTTF::MeasureText(13.5f, "Cancel", true)) / 2, g.btn_y + 10, 13.5f, "Cancel", P.text, true);
    uint32_t sb = n ? (share_hot || focus == 0 ? P.accent : P.accent) : P.line;
    MDraw::RoundRect(g.share_x, g.btn_y, g.btn_w, g.btn_h, 10, sb, sb, n ? 255 : 120);
    if (focus == 0) MDraw::RoundOutline(g.share_x - 2, g.btn_y - 2, g.btn_w + 4, g.btn_h + 4, 12, P.text, 180);
    FontTTF::DrawText(g.share_x + (g.btn_w - FontTTF::MeasureText(13.5f, "Share", true)) / 2, g.btn_y + 10, 13.5f, "Share", 0xFFFFFFFF, true);
    if (when) { (void)when; }
}

// ---- sharing mark (pill) ----

static bool pill_info(char* app, int cap, int* count) {
    app[0] = 0;
    int n = 0;
    SpinLockGuard g(g_lock);
    for (int i = 0; i < MAX_SESS; i++) {
        Session& s = g_sess[i];
        if (!s.used || s.state != S_STREAMING || s.stopping) continue;
        if (n == 0) scpy_(app, s.app, cap);
        n++;
    }
    if (count) *count = n;
    return n > 0;
}

// the mark is drawn by the picker's file, in the theme's look. where it stands is kept for the pointer
static int g_mark[4], g_stop[4]; static uint64_t g_mark_ms = 0;
static bool on_stop(int mx, int my) { return g_mark_ms && mx >= g_stop[0] - 4 && mx < g_stop[0] + g_stop[2] + 4 && my >= 0 && my < g_stop[1] + g_stop[3] + 4; }
static void draw_mark() {
    char app[64]; int count = 0;
    const uint64_t now = Timer::GetRealMs64();
    if (!pill_info(app, sizeof(app), &count)) {
        if (g_mark_ms) { g_mark_ms = 0; Graphics::RequestFullRepaint(); }
        return;
    }
    if (!g_mark_ms) g_mark_ms = now;
    KCastPicker::LiveMark(app, count - 1, (uint32_t)(now - g_mark_ms), on_stop(Mouse::mx, Mouse::my), g_mark, g_stop);
}

// ---- input ----

bool HandleKey(int key, bool pressed) {
    if (KCastPicker::IsOpen()) return KCastPicker::Key(key, pressed, false, false, false);
    if (!PickerActive()) return false;
    if (!pressed) return true;
    int finish = -1;
    {
        SpinLockGuard g(g_lock);
        if (!g_pick.active) return false;
        int n = g_pick.nsrc;
        int sel = g_pick.selected, focus = g_pick.focus;
        const KeyboardState& ks = Keyboard::GetState();
        if (key == (int)KEY_ESC) {
            finish = 1;
        } else if (key == (int)KEY_UP || key == (int)KEY_KP_8) {
            if (sel > 0) sel--;
            focus = -1;
        } else if (key == (int)KEY_DOWN || key == (int)KEY_KP_2) {
            if (sel + 1 < n) sel++;
            focus = -1;
        } else if (key == (int)KEY_LEFT) {
            if (focus == 1) focus = 0;
            else if (focus <= 0 && sel > 0) { sel--; focus = -1; }
        } else if (key == (int)KEY_RIGHT) {
            if (focus == 0) focus = 1;
            else if (focus <= 0 && sel + 1 < n) { sel++; focus = -1; }
        } else if (key == (int)KEY_TAB) {
            if (ks.shift) focus = (focus == 1) ? 0 : (focus == 0 ? -1 : 1);
            else focus = (focus == -1) ? 0 : (focus == 0 ? 1 : -1);
        } else if (key == (int)KEY_ENTER || key == (int)KEY_KP_ENTER) {
            if (focus == 1) finish = 1;
            else if (n > 0 && sel >= 0 && sel < n) finish = 0;
        } else if (key == (int)KEY_SPACE) {
            if (focus == 1) finish = 1;
            else if (n > 0 && sel >= 0 && sel < n) finish = 0;
        }
        if (finish < 0) {
            if (sel < 0) sel = 0;
            if (sel >= n) sel = n ? n - 1 : 0;
            g_pick.selected = sel;
            g_pick.focus = focus;
        }
    }
    if (finish >= 0) picker_finish(finish);
    Graphics::MarkUIDirty();
    return true;
}

bool HandlePointer(int mx, int my, bool down, bool clicked) {
    if (KCastPicker::IsOpen()) return KCastPicker::HandleInput(mx, my, down, clicked);
    // the stop button is on top of everything.
    if (clicked && SharingActive()) {
        if (on_stop(mx, my)) {
            stop_all_streams(true);
            return true;
        }
    }
    if (!PickerActive()) return false;
    int finish = -1;
    if (clicked) {
        SpinLockGuard g(g_lock);
        if (g_pick.active) {
            int n = g_pick.nsrc;
            PickGeo geo = picker_geo(n);
            picker_scroll_for(g_pick.selected, geo.rows, n, &g_pick_scroll);
            if (mx >= geo.share_x && mx < geo.share_x + geo.btn_w &&
                my >= geo.btn_y && my < geo.btn_y + geo.btn_h) {
                if (n > 0) finish = 0;
            } else if (mx >= geo.cancel_x && mx < geo.cancel_x + geo.btn_w &&
                       my >= geo.btn_y && my < geo.btn_y + geo.btn_h) {
                finish = 1;
            } else if (mx >= geo.x + 14 && mx < geo.x + geo.w - 14 &&
                       my >= geo.list_y && my < geo.list_y + geo.rows * geo.row_h) {
                int r = (my - geo.list_y) / geo.row_h;
                int idx = g_pick_scroll + r;
                if (idx >= 0 && idx < n) { g_pick.selected = idx; g_pick.focus = -1; }
            }
        }
    }
    if (finish >= 0) picker_finish(finish);
    Graphics::MarkUIDirty();
    return true;
}

// ---- capture job ----

static void ring_copy_job(const CapJob& j) {
    KcastRing* hdr = ring_hdr(&j.ring);
    if (!hdr) return;
    uint32_t slot = j.slot;
    uint32_t base = ring_pixel_off(&j.ring, slot);
    if (j.masks.full) {
        ring_fill_rect(&j.ring, slot, 0, 0, (int)j.out_w, (int)j.out_h, MASK_COLOR);
    } else {
        for (uint32_t y = 0; y < j.out_h; y++) {
            uint32_t dst_off = base + y * j.stride;
            int sy = j.sy + (int)y;
            // copy the visible part of this row from the source.
            int dx0 = 0, dx1 = (int)j.out_w;
            int sx0 = j.sx;
            if (sx0 < 0) { dx0 = -sx0; }
            if (sy < 0 || sy >= (int)j.src_h) {
                ring_fill_seg(&j.ring, dst_off, j.out_w * 4u, MASK_COLOR);
                continue;
            }
            if (dx0 > 0) ring_fill_seg(&j.ring, dst_off, (uint32_t)dx0 * 4u, MASK_COLOR);
            int n = dx1 - dx0;
            if (sx0 + dx0 < 0) { int skip = -(sx0 + dx0); dx0 += skip; n -= skip; }
            if (sx0 + dx0 + n > (int)j.src_w) n = (int)j.src_w - (sx0 + dx0);
            if (n > 0) {
                const uint8_t* src_row = j.src + (size_t)sy * j.src_pitch + (size_t)(sx0 + dx0) * 4u;
                ring_write_seg(&j.ring, dst_off + (uint32_t)dx0 * 4u, src_row, (uint32_t)n * 4u);
                dx0 += n;
            }
            if (dx0 < dx1) ring_fill_seg(&j.ring, dst_off + (uint32_t)dx0 * 4u,
                                         (uint32_t)(dx1 - dx0) * 4u, MASK_COLOR);
        }
        for (int i = 0; i < j.masks.n; i++) {
            Rect r = j.masks.r[i];
            ring_fill_rect(&j.ring, slot, r.x, r.y, r.w, r.h, MASK_COLOR);
        }
    }
    // publish the slot metadata, then newest.
    KcastRing* h = hdr;
    int ns = (int)slot;
    if (ns < 0 || ns >= (int)KCAST_SLOTS) return;
    h->slot[ns].seq = j.seq;
    h->slot[ns].t_ns = j.t_ns;
    if (j.damage_full || j.ndamage <= 0) {
        h->slot[ns].nrects = 1;
        h->slot[ns].rect[0].x = 0; h->slot[ns].rect[0].y = 0;
        h->slot[ns].rect[0].w = j.out_w; h->slot[ns].rect[0].h = j.out_h;
    } else {
        int n = j.ndamage;
        if (n > (int)KCAST_MAX_RECTS) n = (int)KCAST_MAX_RECTS;
        h->slot[ns].nrects = (uint32_t)n;
        for (int i = 0; i < n; i++) {
            h->slot[ns].rect[i].x = (uint32_t)j.damage[i].x;
            h->slot[ns].rect[i].y = (uint32_t)j.damage[i].y;
            h->slot[ns].rect[i].w = (uint32_t)j.damage[i].w;
            h->slot[ns].rect[i].h = (uint32_t)j.damage[i].h;
        }
    }
    __atomic_store_n(&h->newest, slot, __ATOMIC_RELEASE);
    __asm__ __volatile__("mfence" ::: "memory");
}

static void post_frame_event(const CapJob& j) {
    uint32_t file = 0;
    bool ok = false;
    uint32_t kind = 0;
    {
        SpinLockGuard g(g_lock);
        Session* s = find_session_locked(j.sid);
        if (s && s->state == S_STREAMING) {
            file = (uint32_t)s->file;
            kind = s->kind;
            ok = (file != (uint32_t)-1);
        }
    }
    if (ok && file < MAX_FILES) __atomic_fetch_add(&g_cn[7], 1, __ATOMIC_RELAXED);
    if (ok && file < MAX_FILES) ev_frame((int)file, j.sid, kind, j.out_w, j.out_h, j.stride);
}

bool ApJobPending() { return __atomic_load_n(&g_job.state, __ATOMIC_ACQUIRE) == 1; }

void ApJobService() {
    int st = __atomic_load_n(&g_job.state, __ATOMIC_ACQUIRE);
    if (st != 1) return;
    int expected = 1;
    if (!__atomic_compare_exchange_n(&g_job.state, &expected, 2, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;
    __asm__ __volatile__("" ::: "memory");
    CapJob& j = g_job;
    ring_copy_job(j);
    post_frame_event(j);
    __atomic_store_n(&g_job.state, 0, __ATOMIC_RELEASE);
}

void WaitFrameRead() {
    for (;;) {
        int st = __atomic_load_n(&g_job.state, __ATOMIC_ACQUIRE);
        if (st == 0) return;
        if (st == 1) {
            SMP::KickOneIdle();
            static int spin;
            if (++spin > 20000) { spin = 0; ApJobService(); }
        }
        __asm__ __volatile__("pause" ::: "memory");
    }
}

static uint32_t pick_slot_locked(const Ring* r, uint32_t next) {
    KcastRing* hdr = ring_hdr(r);
    uint32_t reading = hdr ? __atomic_load_n(&hdr->reading, __ATOMIC_ACQUIRE) : ~0u;
    uint32_t slot = next % r->slots;
    for (uint32_t i = 0; i < r->slots; i++) {
        uint32_t try_s = (next + i) % r->slots;
        if (try_s != reading) { slot = try_s; break; }
    }
    return slot;
}

static bool window_scratch_render(Session* s, Window* w) {
    if (!s || !w) return false;
    uint32_t sw = (uint32_t)Graphics::GetWidth(), sh = (uint32_t)Graphics::GetHeight();
    uint32_t pitch = Graphics::GetPitch();
    if (sw == 0 || sh == 0 || pitch == 0) return false;
    if (!s->scratch) {
        uint32_t bytes = pitch * sh;
        s->scratch = (uint8_t*)PMM::AllocBytes(bytes);
        if (!s->scratch) return false;
        s->scratch_bytes = bytes;
        s->scratch_pitch = pitch;
    }
    int cx = 0, cy = 0, cw = 0, ch = 0;
    bool hadclip = Graphics::GetClip(cx, cy, cw, ch);
    int sx0 = 0, sy0 = 0, sx1 = 0, sy1 = 0;
    bool hadsc = Graphics::GetScissor(sx0, sy0, sx1, sy1);
    Graphics::SetMarkSuppress(true);
    // a wayland window (firefox) only draws inside a scissored pass, and writes to the back
    // buffer itself; without both its picture stays empty.
    Graphics::SetScissor(w->content_x, w->content_y, w->content_w, w->content_h);
    Graphics::ClearClipRect();
    Graphics::SetCaptureTarget(s->scratch);
    Graphics::FillRect(w->content_x, w->content_y, w->content_w, w->content_h, w->bg_color | 0xFF000000u);
    if (w->render && w->content_w > 0 && w->content_h > 0) {
        Graphics::PushClipRect(w->content_x, w->content_y, w->content_w, w->content_h);
        Graphics::SetContentDraw(true);
        w->render(w, w->content_x, w->content_y, w->content_w, w->content_h);
        Graphics::SetContentDraw(false);
        Graphics::PopClipRect();
    }
    Graphics::SetCaptureTarget(nullptr);
    if (hadsc) Graphics::SetScissor(sx0, sy0, sx1, sy1); else Graphics::ClearScissor();
    if (hadclip) Graphics::SetClipRect(cx, cy, cw, ch); else Graphics::ClearClipRect();
    Graphics::SetMarkSuppress(false);
    return true;
}

static void accumulate_damage_locked(Session* s, const Rect* rects, int count, bool full) {
    if (full) { s->pend_full = true; s->npend = 0; return; }
    if (s->pend_full) return;
    for (int i = 0; i < count; i++) {
        Rect r = rects[i];
        if (r.w <= 0 || r.h <= 0) continue;
        if (s->npend >= KCAST_MAX_RECTS) { s->pend_full = true; s->npend = 0; return; }
        s->pend[s->npend++] = r;
    }
}

static void clip_damage_for_output(const Session& s, Window* wsrc, Rect* out, int* n, bool* full) {
    *n = 0; *full = false;
    if (s.pend_full) { *full = true; return; }
    int w = (int)s.out_w, h = (int)s.out_h;
    if (s.kind == KCAST_SCREEN) {
        for (int i = 0; i < s.npend; i++) {
            Rect r = s.pend[i];
            if (r.x < 0) { r.w += r.x; r.x = 0; }
            if (r.y < 0) { r.h += r.y; r.y = 0; }
            if (r.x + r.w > w) r.w = w - r.x;
            if (r.y + r.h > h) r.h = h - r.y;
            if (r.w <= 0 || r.h <= 0) continue;
            if (*n >= KCAST_MAX_RECTS) { *full = true; return; }
            out[(*n)++] = r;
        }
    } else {
        // a window's own content: any screen damage that touches the window,
        // or its paint generation change, marks the whole content changed.
        (void)wsrc;
        if (s.npend > 0) { *full = true; return; }
    }
}

// where frames of a stream go, one line every 5 s while something is shared
static uint64_t g_cn_ms = 0;
static void census() {
    const uint64_t t = Timer::GetRealMs64();
    if (!g_cn_ms) g_cn_ms = t;
    if (t - g_cn_ms < 5000) return;
    g_cn_ms = t;
    static const char* const nm[8] = { " presents=", " busy=", " early=", " due=", " same=", " norender=", " jobs=", " sent=" };
    SerialLogger::Log("[kcast] 5 s:");
    for (int i = 0; i < 8; i++) { SerialLogger::Log(nm[i]); SerialLogger::LogDec(g_cn[i]); }
    SerialLogger::Log("\r\n");
    for (int i = 0; i < 8; i++) g_cn[i] = 0;
}

static void on_present_impl(const Rect* rects, int count, bool full) {
    if (!SharingActive()) return;
    g_cn[0]++; census();
    // accumulate damage for all streaming sessions.
    bool any_due = false;
    uint32_t due_id = 0;
    {
        SpinLockGuard g(g_lock);
        uint64_t now = Timer::GetRealMs64();
        for (int i = 0; i < MAX_SESS; i++) {
            Session& s = g_sess[i];
            if (!s.used || s.state != S_STREAMING || s.stopping || s.preparing) continue;
            accumulate_damage_locked(&s, rects, count, full);
            if (__atomic_load_n(&g_job.state, __ATOMIC_ACQUIRE) != 0) { g_cn[1]++; continue; }
            uint64_t interval = 1000ull / (s.last_cap_fps ? s.last_cap_fps : 30u);
            if (s.last_cap_fps == 0) interval = 33;
            if (s.last_cap_ms && (now - s.last_cap_ms) < interval && s.have_frame) { g_cn[2]++; continue; }
            if (!s.have_frame || s.pend_full || s.npend > 0) {
                s.preparing = 1;
                any_due = true;
                due_id = s.id;
                break;
            }
        }
    }
    if (!any_due) return;
    g_cn[3]++;
    // snapshot the session fields for preparation.
    Session snap;
    memset(&snap, 0, sizeof(snap));
    bool have = false;
    {
        SpinLockGuard g(g_lock);
        Session* s = find_session_locked(due_id);
        if (s && s->state == S_STREAMING && !s->stopping) {
            snap = *s;
            // ring pages pointer is owned by the session; it stays alive while preparing.
            have = true;
        } else if (s) {
            s->preparing = 0;
        }
    }
    if (!have) return;
    Window* wsrc = (snap.kind == KCAST_WINDOW) ? WindowManager::GetWindow(snap.win_id) : nullptr;
    bool abort = false;
    uint32_t desired_w = 0, desired_h = 0;
    if (snap.kind == KCAST_WINDOW) {
        if (!wsrc || wsrc->state == WIN_CLOSED || wsrc->content_w <= 0 || wsrc->content_h <= 0) {
            abort = true;
        } else {
            desired_w = (uint32_t)wsrc->content_w;
            desired_h = (uint32_t)wsrc->content_h;
        }
    } else {
        desired_w = (uint32_t)Graphics::GetWidth();
        desired_h = (uint32_t)Graphics::GetHeight();
        if (desired_w == 0 || desired_h == 0) abort = true;
    }
    if (!abort && (desired_w != snap.ring.w || desired_h != snap.ring.h)) {
        // size changed: rebuild the ring and tell kcastd with SIZE.
        for (bool wait = true; wait;) {
            SpinLockGuard g(g_lock);
            Session* s = find_session_locked(due_id);
            wait = (s && s->ring_refs > 0);
            if (wait && s->stopping) { abort = true; break; }
            if (wait) __asm__ __volatile__("pause" ::: "memory");
        }
        Ring nr;
        if (!ring_alloc(&nr, desired_w, desired_h)) abort = true;
        else {
            Ring oldr;
            uint32_t file = 0, kind = 0;
            {
                SpinLockGuard g(g_lock);
                Session* s = find_session_locked(snap.id);
                if (!s || s->state != S_STREAMING || s->stopping) {
                    abort = true;
                } else {
                    oldr = s->ring;
                    s->ring = nr;
                    s->out_w = desired_w; s->out_h = desired_h;
                    s->have_frame = false; s->npend = 0; s->pend_full = true;
                    s->seq = 0; s->next_slot = 0;
                    file = (uint32_t)s->file; kind = s->kind;
                    snap.ring = nr; snap.out_w = desired_w; snap.out_h = desired_h;
                    snap.have_frame = false; snap.pend_full = true; snap.npend = 0;
                    snap.last_mask_hash = 0; snap.last_paint_gen = 0;
                }
            }
            if (!abort) {
                ring_free(&oldr);
                ev_size((int)file, snap.id, kind, desired_w, desired_h, nr.stride);
                Graphics::MarkFullScreenDirty();
            } else {
                ring_free(&nr);
            }
        }
    }
    if (abort) {
        {
            SpinLockGuard g(g_lock);
            Session* s = find_session_locked(due_id);
            if (s) s->preparing = 0;
        }
        if (snap.kind == KCAST_WINDOW && (!wsrc || wsrc->state == WIN_CLOSED)) {
            stop_session(due_id, true, false);
        }
        return;
    }
    MaskSet ms;
    build_masks(snap, wsrc, &ms);
    uint32_t mh = mask_hash(ms);
    bool mask_changed = (snap.last_mask_hash != 0 && snap.last_mask_hash != mh);
    bool first = !snap.have_frame;
    uint32_t paint_gen = wsrc ? wsrc->paint_gen : 0;
    bool win_changed = (snap.kind == KCAST_WINDOW) && (first || paint_gen != snap.last_paint_gen || snap.pend_full);
    // paint_gen only counts whole redraws. an app that repaints a few lines marks just those, so damage inside the
    // window is a change too. a window moving over it costs a frame more, a missed change would freeze the picture
    for (int i = 0; wsrc && !win_changed && i < snap.npend; i++) {
        const Rect& r = snap.pend[i];
        win_changed = r.x < wsrc->content_x + wsrc->content_w && r.x + r.w > wsrc->content_x && r.y < wsrc->content_y + wsrc->content_h && r.y + r.h > wsrc->content_y;
    }
    if (snap.kind == KCAST_WINDOW && !win_changed && !mask_changed) {
        // nothing about this window changed; drop pending damage and wait.
        g_cn[4]++;
        SpinLockGuard g(g_lock);
        Session* s = find_session_locked(due_id);
        if (s) { s->preparing = 0; s->npend = 0; s->pend_full = false; }
        return;
    }
    if (snap.kind == KCAST_SCREEN && !first && !mask_changed && !snap.pend_full && snap.npend == 0) {
        SpinLockGuard g(g_lock);
        Session* s = find_session_locked(due_id);
        if (s) s->preparing = 0;
        return;
    }
    const uint8_t* src = nullptr;
    uint32_t src_pitch = 0, src_w = 0, src_h = 0;
    int sx = 0, sy = 0;
    if (snap.kind == KCAST_SCREEN) {
        uint8_t* bb = Graphics::GetBackBuffer();
        if (!bb) {
            SpinLockGuard g(g_lock);
            Session* s = find_session_locked(due_id);
            if (s) s->preparing = 0;
            return;
        }
        src = bb;
        src_pitch = Graphics::GetPitch();
        src_w = (uint32_t)Graphics::GetWidth();
        src_h = (uint32_t)Graphics::GetHeight();
        sx = 0; sy = 0;
    } else {
        // render the window's own content into the stream's scratch buffer.
        uint8_t* scratch = nullptr;
        uint32_t scratch_bytes = 0;
        {
            SpinLockGuard g(g_lock);
            Session* s = find_session_locked(due_id);
            if (s) { scratch = s->scratch; scratch_bytes = s->scratch_bytes; }
        }
        (void)scratch; (void)scratch_bytes;
        // window_scratch_render uses the session's scratch pointer; do it under a
        // short local read then re-store. the session is marked preparing so it
        // cannot be freed by stop until we clear that.
        // take a temporary pointer through the live session.
        // note: stop_session waits for preparing to clear before freeing.
        Session* live = nullptr;
        {
            SpinLockGuard g(g_lock);
            live = find_session_locked(due_id);
        }
        // do not keep a lock across the app render; stop_session waits for preparing.
        if (!live || !window_scratch_render(live, wsrc)) {
            g_cn[5]++;
            SpinLockGuard g(g_lock);
            Session* s = find_session_locked(due_id);
            if (s) s->preparing = 0;
            return;
        }
        src = live->scratch;
        src_pitch = live->scratch_pitch;
        src_w = (uint32_t)Graphics::GetWidth();
        src_h = (uint32_t)Graphics::GetHeight();
        sx = wsrc->content_x; sy = wsrc->content_y;
    }
    Rect dmg[KCAST_MAX_RECTS];
    int ndmg = 0;
    bool dfull = false;
    if (first || mask_changed || snap.kind == KCAST_WINDOW) {
        dfull = true;
    } else {
        clip_damage_for_output(snap, wsrc, dmg, &ndmg, &dfull);
        if (ndmg == 0 && !dfull) dfull = true;
    }
    // fill and post the job.
    bool posted = false;
    uint32_t slot = 0;
    uint64_t seq = 0;
    uint32_t file = 0, kind = snap.kind;
    {
        SpinLockGuard g(g_lock);
        Session* s = find_session_locked(due_id);
        if (s && s->state == S_STREAMING && !s->stopping && s->preparing == 1) {
            slot = pick_slot_locked(&s->ring, s->next_slot);
            s->next_slot = (slot + 1) % s->ring.slots;
            seq = ++s->seq;
            uint64_t now = Timer::GetRealMs64();
            CapJob& j = g_job;
            j.sid = s->id;
            j.ring = s->ring;
            j.src = src;
            j.src_pitch = src_pitch;
            j.src_w = src_w; j.src_h = src_h;
            j.sx = sx; j.sy = sy;
            j.out_w = s->out_w; j.out_h = s->out_h; j.stride = s->ring.stride;
            j.slot = slot;
            j.seq = seq;
            j.t_ns = now * 1000000ull;
            j.masks = ms;
            j.ndamage = ndmg;
            j.damage_full = dfull;
            for (int i = 0; i < ndmg && i < KCAST_MAX_RECTS; i++) j.damage[i] = dmg[i];
            s->last_cap_ms = now;
            s->last_mask_hash = mh;
            s->have_frame = true;
            s->last_paint_gen = paint_gen;
            s->npend = 0; s->pend_full = false;
            s->preparing = 0;
            __atomic_store_n(&g_job.state, 1, __ATOMIC_RELEASE);
            posted = true;
            file = (uint32_t)s->file;
        } else if (s) {
            s->preparing = 0;
        }
    }
    (void)file;
    if (posted) {
        g_cn[6]++;
        if (SMP::OnlineCount() < 2) ApJobService();
        else {
            SMP::KickOneIdle();
            if (SMP::OnlineCount() > 2) SMP::KickOneIdle();
        }
    }
}

void OnPresent(const Rect* rects, int count, bool full) {
    uint64_t t0 = __builtin_ia32_rdtsc();
    on_present_impl(rects, count, full);
    uint64_t t1 = __builtin_ia32_rdtsc();
    static int s_stats = -1;
    if (s_stats < 0) s_stats = ls_boot_flag("kurono.kcast.stats=1") ? 1 : 0;
    if (!s_stats || !SharingActive()) return;
    static uint64_t acc = 0, mx = 0;
    static uint32_t num = 0;
    uint64_t d = t1 - t0;
    acc += d; if (d > mx) mx = d; num++;
    if (num < 100) return;
    uint64_t hz = CPUDetect::GetInfo().frequency.tsc_frequency;
    if (hz < 1000000ull) hz = 2000000000ull;
    uint64_t us_avg = acc * 1000000ull / hz / (num ? num : 1);
    uint64_t us_max = mx * 1000000ull / hz;
    SerialLogger::Log("[kcast] onpresent frames=");
    SerialLogger::LogDec((int)num);
    SerialLogger::Log(" avg_us=");
    SerialLogger::LogDec((int)us_avg);
    SerialLogger::Log(" max_us=");
    SerialLogger::LogDec((int)us_max);
    SerialLogger::Log(" copy=ap\r\n");
    acc = 0; mx = 0; num = 0;
}

// ---- tick, privacy hooks, lock ----

void TestWindowHook(int win_id, int x, int y, int w, int h) {
    static int on = -1;
    if (on < 0)
        on = (ls_boot_flag("kurono.kcasttest=1") && ls_boot_flag("kurono.kcasttest.pass=1")) ? 1 : 0;
    if (!on) return;
    static int target = 0, logged = 0;
    if (!target) { target = win_id; }
    if (win_id != target) return;
    if (!logged) {
        logged = 1;
        SerialLogger::Log("[kcast] test password rect on window ");
        SerialLogger::LogDec(win_id);
        SerialLogger::Log("\r\n");
    }
    (void)w; (void)h;
    AddSensitiveRect(x + 30, y + 30, 240, 36);
}

void Tick() {
    reap_deferred_thumbs();
    if (PickerActive()) picker_show();
    // what the mark and the frames need repainted is said here, before the passes of a frame
    {
        static uint64_t next = 0, till = 0; static bool was = false; static int ox[MAX_SESS], oy[MAX_SESS], ow[MAX_SESS], oh[MAX_SESS];
        const uint64_t t = Timer::GetRealMs64(); const bool on = SharingActive();
        if (on != was) { was = on; till = t + 700; Graphics::RequestFullRepaint(); Graphics::MarkUIDirty(); }
        if (t < till) { Graphics::RequestFullRepaint(); Graphics::RequestFrameAt((uint32_t)t + 1); }
        else if (on && t >= next) { next = t + 50; if (g_mark[2] > 0) Graphics::MarkDirty(g_mark[0] - 6, 0, g_mark[2] + 12, 40); Graphics::MarkUIDirty(); Graphics::RequestFrameAt((uint32_t)t + 50); }
        for (int i = 0; on && i < MAX_SESS; i++) {
            Window* w = g_sess[i].used && g_sess[i].kind == KCAST_WINDOW ? WindowManager::GetWindow(g_sess[i].win_id) : nullptr;
            if (!w) continue;
            if (ox[i] != w->x || oy[i] != w->y || ow[i] != w->w || oh[i] != w->h) {
                Graphics::MarkDirty(ox[i] - 12, oy[i] - 12, ow[i] + 24, oh[i] + 24); Graphics::MarkDirty(w->x - 12, w->y - 12, w->w + 24, w->h + 24);
                ox[i] = w->x; oy[i] = w->y; ow[i] = w->w; oh[i] = w->h;
            }
        }
    }
    // test only: mark the first live window private when asked.
    static int s_priv = -1;
    static bool s_priv_done = false;
    if (s_priv < 0)
        s_priv = (ls_boot_flag("kurono.kcasttest=1") && ls_boot_flag("kurono.kcasttest.priv=1")) ? 1 : 0;
    if (s_priv && !s_priv_done) {
        Window* ws = WindowManager::GetWindows();
        for (int i = 0; ws && i < WM_MAX_WINDOWS; i++) {
            Window* w = &ws[i];
            if (w->state == WIN_CLOSED || w->state == WIN_MINIMIZED || w->content_w <= 0) continue;
            SetWindowPrivate(w->id, true);
            s_priv_done = true;
            SerialLogger::Log("[kcast] test private window ");
            SerialLogger::LogDec(w->id);
            SerialLogger::Log("\r\n");
            break;
        }
    }
    // clean sensitive rect lists of closed windows.
    for (int i = 0; i < MAX_SENS; i++) {
        if (!g_sens[i].used) continue;
        Window* w = WindowManager::GetWindow(g_sens[i].win_id);
        if (!w || w->state == WIN_CLOSED) g_sens[i].used = false;
    }
    if (PickerActive()) {
        uint64_t now = Timer::GetRealMs64();
        uint64_t opened = 0;
        {
            SpinLockGuard g(g_lock);
            if (g_pick.active) opened = g_pick.open_ms;
        }
        // test only: kurono.kcasttest=1 with kurono.kcasttest.auto=1 answers the picker with the
        // screen from the kernel.
        static int s_auto = -1;
        static int s_auto_n = 0;
        if (s_auto < 0) {
            if (ls_boot_flag("kurono.kcasttest=1") && ls_boot_flag("kurono.kcasttest.auto=2")) s_auto = 2;
            else if (ls_boot_flag("kurono.kcasttest=1") && ls_boot_flag("kurono.kcasttest.auto=1")) s_auto = 1;
            else s_auto = 0;
        }
        if (s_auto == 2 || (s_auto == 1 && s_auto_n == 0)) {
            s_auto_n++;
            picker_thumbs_update(true);
            picker_finish(0);
        } else {
            if (opened && now > opened && (now - opened) >= (uint64_t)PICKER_TIMEOUT_MS) picker_finish(2);
        }
        Graphics::MarkUIDirty();
    }
    // end streams whose window closed or whose screen went away.
    uint32_t end_ids[MAX_SESS];
    int ne = 0;
    bool lock_or_off = LockScreen::IsUp() || ScreenPower::IsOff();
    {
        SpinLockGuard g(g_lock);
        for (int i = 0; i < MAX_SESS; i++) {
            Session& s = g_sess[i];
            if (!s.used || s.state != S_STREAMING || s.stopping) continue;
            if (lock_or_off) { end_ids[ne++] = s.id; continue; }
            if (s.kind == KCAST_WINDOW) {
                Window* w = WindowManager::GetWindow(s.win_id);
                if (!w || w->state == WIN_CLOSED) end_ids[ne++] = s.id;
            }
        }
    }
    for (int i = 0; i < ne; i++) stop_session(end_ids[i], true, false);
}

void OnScreenLocked() {
    if (PickerActive()) picker_finish(2);
    stop_all_streams(true);
    // any granted request not started is dropped too.
    uint32_t ids[MAX_SESS];
    int n = 0;
    {
        SpinLockGuard g(g_lock);
        for (int i = 0; i < MAX_SESS; i++) {
            Session& s = g_sess[i];
            if (s.used && s.state == S_GRANTED) ids[n++] = s.id;
        }
    }
    for (int i = 0; i < n; i++) stop_session(ids[i], false, false);
}

bool SharingActive() {
    return __atomic_load_n(&g_streaming_i, __ATOMIC_ACQUIRE) > 0;
}

void SetWindowPrivate(int win_id, bool on) {
    SpinLockGuard g(g_lock);
    if (on) {
        for (int i = 0; i < MAX_PRIV; i++) {
            if (g_priv[i].used && g_priv[i].win_id == win_id) return;
            if (!g_priv[i].used) { g_priv[i].used = true; g_priv[i].win_id = win_id; break; }
        }
    } else {
        for (int i = 0; i < MAX_PRIV; i++)
            if (g_priv[i].used && g_priv[i].win_id == win_id) g_priv[i].used = false;
    }
    Graphics::RequestFullRepaint();
}

bool IsWindowPrivate(int win_id) {
    SpinLockGuard g(g_lock);
    return is_private_locked(win_id);
}

void BeginWindowMask(int win_id) {
    g_cur_mask_win = win_id;
    int sx0 = 0, sy0 = 0, sx1 = 0, sy1 = 0;
    bool sc = Graphics::GetScissor(sx0, sy0, sx1, sy1);
    bool full = !sc || (sx0 <= 0 && sy0 <= 0 && sx1 >= Graphics::GetWidth() && sy1 >= Graphics::GetHeight());
    if (!full && sc) {
        // a partial scissor pass: keep what earlier passes recorded and merge.
        return;
    }
    int slot = -1;
    for (int i = 0; i < MAX_SENS; i++) {
        if (g_sens[i].used && g_sens[i].win_id == win_id) { slot = i; break; }
        if (!g_sens[i].used && slot < 0) slot = i;
    }
    if (slot < 0) {
        // reuse a slot whose window is gone.
        for (int i = 0; i < MAX_SENS; i++) {
            Window* w = WindowManager::GetWindow(g_sens[i].win_id);
            if (!w || w->state == WIN_CLOSED) { slot = i; break; }
        }
    }
    if (slot < 0) slot = 0;
    g_sens[slot].used = true;
    g_sens[slot].win_id = win_id;
    g_sens[slot].n = 0;
}

void AddSensitiveRect(int x, int y, int w, int h) {
    if (g_cur_mask_win < 0 || w <= 0 || h <= 0) return;
    Window* win = WindowManager::GetWindow(g_cur_mask_win);
    if (!win) return;
    int lx = x - win->content_x, ly = y - win->content_y;
    if (lx < 0) { w += lx; lx = 0; }
    if (ly < 0) { h += ly; ly = 0; }
    if (lx + w > win->content_w) w = win->content_w - lx;
    if (ly + h > win->content_h) h = win->content_h - ly;
    if (w <= 0 || h <= 0) return;
    SensList* sl = nullptr;
    for (int i = 0; i < MAX_SENS; i++)
        if (g_sens[i].used && g_sens[i].win_id == g_cur_mask_win) { sl = &g_sens[i]; break; }
    if (!sl) {
        BeginWindowMask(g_cur_mask_win);
        for (int i = 0; i < MAX_SENS; i++)
            if (g_sens[i].used && g_sens[i].win_id == g_cur_mask_win) { sl = &g_sens[i]; break; }
    }
    if (!sl) return;
    Rect nr = Rect{ lx, ly, w, h };
    for (int i = 0; i < sl->n; i++) {
        Rect& o = sl->r[i];
        if (o.x == nr.x && o.y == nr.y && o.w == nr.w && o.h == nr.h) return;
    }
    if (sl->n >= MAX_SENS_RECTS) return;
    sl->r[sl->n++] = nr;
}

// the red frame of every shared window, and its pieces for a moment after it ended
// id: the window just drawn. -1: what is left over, the falling pieces of a window that is gone
static bool g_fr_any = false;
static void draw_live_frames(int id) {
    if (!g_fr_any && !SharingActive()) return;
    struct Fr { int win; int x, y, w, h; uint64_t gone; bool used; };
    static Fr fr[MAX_SESS];
    const uint64_t now = Timer::GetRealMs64();
    bool live[MAX_SESS] = {};
    {
        SpinLockGuard g(g_lock);
        for (int i = 0; i < MAX_SESS; i++) {
            const Session& s = g_sess[i];
            if (!s.used || s.state != S_STREAMING || s.stopping || s.kind != KCAST_WINDOW) continue;
            Window* w = WindowManager::GetWindow(s.win_id);
            if (!w || w->state == WIN_CLOSED || w->state == WIN_MINIMIZED || !w->visible) continue;
            fr[i] = { w->id, w->x, w->y, w->w, w->h, 0, true }; live[i] = true;
        }
    }
    for (int i = 0; i < MAX_SESS; i++) {
        if (!fr[i].used) continue;
        if (!live[i] && !fr[i].gone) fr[i].gone = now;
        if (id >= 0 ? fr[i].win != id : (live[i] || WindowManager::GetWindow(fr[i].win) != nullptr)) {
            if (!live[i] && now - fr[i].gone > 3000) fr[i].used = false;   // covered or minimized: nobody saw it fall
            continue;
        }
        bool more = KCastPicker::LiveFrame(fr[i].x, fr[i].y, fr[i].w, fr[i].h, live[i] ? -1 : (int)(now - fr[i].gone));
        if (!live[i] && !more) fr[i].used = false;
    }
    g_fr_any = false;
    for (int i = 0; i < MAX_SESS; i++) g_fr_any |= fr[i].used;
}
void AfterWindow(int win_id) { draw_live_frames(win_id); }

void RenderOverlay() {
    if (KCastPicker::IsOpen()) return;          // it owns the whole picture
    draw_live_frames(-1);
    draw_mark();
}

// ---- device syscall entry points ----

uint32_t Readiness(const LinuxFd* f) {
    if (!f || f->type != LFD_KCAST) return 0;
    int slot = f->backend_fd;
    if (slot < 0 || slot >= MAX_FILES) return 0;
    bool ready = false;
    {
        SpinLockGuard g(g_lock);
        if (g_files[slot].used) {
            KEventQ& q = g_files[slot].q;
            ready = (q.head != q.tail);
        }
    }
    return ready ? 1u : 0u;
}

bool ReadReady(uint32_t slot) {
    if (slot >= MAX_FILES) return false;
    SpinLockGuard g(g_lock);
    if (!g_files[slot].used) return false;
    KEventQ& q = g_files[slot].q;
    return q.head != q.tail;
}

int32_t Read(LinuxProcess* p, LinuxFd* f, uint64_t ubuf, uint64_t count) {
    if (!p || !f || f->type != LFD_KCAST) return -9;
    int slot = f->backend_fd;
    if (slot < 0 || slot >= MAX_FILES) return -9;
    if (count < sizeof(KcastEvent)) return -22;
    KcastEvent ev;
    bool got = false;
    {
        SpinLockGuard g(g_lock);
        if (!g_files[slot].used) return -9;
        KEventQ& q = g_files[slot].q;
        if (q.head != q.tail) {
            ev = q.ev[q.head];
            q.head = (q.head + 1) % EV_N;
            got = true;
        }
    }
    if (!got) return -11;
    if (UAccess::CopyToUser(ubuf, &ev, sizeof(ev)) != 0) return -14;
    return (int32_t)sizeof(ev);
}

int64_t Mmap(LinuxProcess* p, LinuxFd* f, uint64_t addr, uint64_t len,
             uint32_t prot, uint32_t flags, uint64_t offset) {
    (void)addr;
    if (!p || !p->task || !f || f->type != LFD_KCAST) return -9;
    if (offset & 0xFFFFFFFFull) return -22;
    uint32_t id = (uint32_t)(offset >> 32);
    if (!id) {
        // a stream handle knows its one stream: offset 0 is that ring.
        SpinLockGuard g(g_lock);
        int hf = f->backend_fd;
        if (hf >= 0 && hf < MAX_FILES && g_files[hf].used) id = (uint32_t)g_files[hf].stream_id;
    }
    if (!id) return -22;
    if (len == 0) return -22;
    if (flags & 0x10u) return -22;               // MAP_FIXED refused, kernel places it
    // libwebrtc maps every picture MAP_PRIVATE and only reads it: the same frames do, nothing can be written.
    if ((flags & 3u) != 1u && !((flags & 3u) == 2u && !(prot & 2u))) return -22;
    if (prot & 4u) return -13;                   // no PROT_EXEC
    if (len > (1ull << 30)) len = (1ull << 30);
    uint64_t msize = (len + 4095ull) & ~4095ull;
    if (msize == 0) return -22;
    int file = f->backend_fd;
    if (file < 0 || file >= MAX_FILES) return -9;
    Ring ring;
    bool ok = false;
    {
        SpinLockGuard g(g_lock);
        Session* s = find_session_locked(id);
        if (s && s->state == S_STREAMING && file_owns_session_locked(file, s) && s->ring.pages) {
            ring = s->ring;
            s->ring_refs++;
            ok = true;
        }
    }
    if (!ok) return -2;
    uint32_t pages = (uint32_t)(msize / 4096u);
    if (pages > ring.npages) pages = ring.npages;
    if (pages == 0) return -22;
    uint64_t* frames = (uint64_t*)KernelHeap::Alloc((size_t)pages * sizeof(uint64_t));
    if (!frames) return -12;
    for (uint32_t i = 0; i < pages; i++) {
        frames[i] = ring.pages[i];
        PMM::RetainFrame(frames[i]);
    }
    int64_t ret = LinuxSyscall::MapForeignFrames(p->task, 0, (uint64_t)pages * 4096ull,
                                                 prot, flags, frames, pages, 0);
    KernelHeap::Free(frames);
    {
        SpinLockGuard g(g_lock);
        Session* s = find_session_locked(id);
        if (s && s->ring_refs > 0) s->ring_refs--;
    }
    return ret;
}

static void on_picker_answer(void* user, uint32_t id, int status, const Source* src) {
    (void)user;
    uint32_t file = (uint32_t)-1, kind = 0, w = 0, h = 0;
    bool deliver = false;
    {
        SpinLockGuard g(g_lock);
        Session* s = find_session_locked(id);
        if (!s || s->state != S_PICKING) return;
        file = (uint32_t)s->file;
        if (status == 0 && src) {
            s->state = S_GRANTED;
            s->kind = src->kind;
            s->win_id = src->window_id;
            s->out_w = (uint32_t)(src->w > 0 ? src->w : 1);
            s->out_h = (uint32_t)(src->h > 0 ? src->h : 1);
            kind = s->kind; w = s->out_w; h = s->out_h;
            deliver = true;
        } else {
            if (status == 0) status = 1;
            kind = s->kind; w = s->out_w; h = s->out_h;
            file = (uint32_t)s->file;
            clear_session_locked(s);
            deliver = true;
        }
    }
    if (deliver && file < MAX_FILES) ev_answer((int)file, id, status, kind, w, h, w * 4u);
    Graphics::MarkUIDirty();
}

static bool session_valid_window(Window* w) {
    return w && w->state != WIN_CLOSED && w->content_w > 0 && w->content_h > 0;
}

static void clear_granted_session(uint32_t id) {
    SpinLockGuard g(g_lock);
    Session* s = find_session_locked(id);
    if (s && s->state == S_GRANTED) clear_session_locked(s);
}

int32_t Ioctl(LinuxProcess* p, LinuxFd* f, uint32_t cmd, uint64_t arg) {
    if (!p || !f || f->type != LFD_KCAST) return -9;
    int file = f->backend_fd;
    if (file < 0 || file >= MAX_FILES) return -9;
    {
        SpinLockGuard g(g_lock);
        if (!g_files[file].used) return -9;
    }
    if (cmd == KCAST_IOC_ASK) {
        {
            SpinLockGuard g(g_lock);
            if (g_files[file].stream_id != 0) return -1;   // a stream handle can never ask.
        }
        KcastAsk ask;
        if (UAccess::CopyFromUser(&ask, arg, sizeof(ask)) != 0) return -14;
        if (ask.version != KCAST_VERSION) return -22;
        if ((ask.kinds & (KCAST_SCREEN | KCAST_WINDOW)) == 0) return -22;
        if (ask.kinds & ~(KCAST_SCREEN | KCAST_WINDOW)) return -22;
        if (ask.multiple != 0) return -22;
        if (ask.cursor != 0 && ask.cursor != KCAST_CURSOR_HIDDEN && ask.cursor != KCAST_CURSOR_IN_PICTURE)
            return -22;
        char app[64];
        lookup_app(ask.app_pid, app, sizeof(app));
        if (PickerActive()) return -16;   // EBUSY: one question at a time
        uint32_t id = 0;
        bool ok = false;
        {
            SpinLockGuard g(g_lock);
            if (g_pick.active) return -16;
            for (int i = 0; i < MAX_SESS; i++) {
                if (g_sess[i].used) continue;
                Session& s = g_sess[i];
                memset(&s, 0, sizeof(Session));
                s.used = true;
                s.state = S_PICKING;
                id = g_next_id++;
                if (!id) id = g_next_id++;
                s.id = id;
                s.file = file;
                s.app_pid = ask.app_pid;
                s.kinds = ask.kinds;
                s.cursor = ask.cursor;
                scpy_(s.app, app, sizeof(s.app));
                s.seq = 0;
                s.last_cap_ms = 0;
                ok = true;
                break;
            }
        }
        if (!ok) return -24;
        Request req;
        memset(&req, 0, sizeof(req));
        req.id = id;
        req.app_pid = ask.app_pid;
        scpy_(req.app, app, sizeof(req.app));
        req.kinds = ask.kinds;
        req.cursor = ask.cursor;
        Picker::Open(req, on_picker_answer, nullptr);
        return (int32_t)id;
    }
    if (cmd == KCAST_IOC_HANDLE) {
        uint32_t id = (uint32_t)arg;
        if (arg > 0x10000ull) {
            uint32_t id2 = 0;
            if (UAccess::CopyFromUser(&id2, arg, 4) == 0 && id2) id = id2;
        }
        if (!id) return -22;
        int nslot = -1;
        uint32_t kind = 0, w = 0, h = 0, stride = 0;
        bool streaming = false;
        {
            SpinLockGuard g(g_lock);
            if (!g_files[file].used) return -9;
            if (g_files[file].stream_id != 0) return -1;   // a stream handle cannot ask for another.
            Session* s = find_session_locked(id);
            if (!s || s->file != file || (s->state != S_GRANTED && s->state != S_STREAMING))
                return -2;
            for (int i = 0; i < MAX_FILES; i++) if (!g_files[i].used) { nslot = i; break; }
            if (nslot < 0) return -24;
            KFile& nh = g_files[nslot];
            memset(&nh, 0, sizeof(KFile));
            nh.used = true;
            nh.refs = 1;
            nh.stream_id = (int)id;
            nh.owner_file = file;
            nh.pid = g_files[file].pid;
            scpy_(nh.exe, g_files[file].exe, sizeof(nh.exe));
            g_files[file].handle_refs++;
            streaming = (s->state == S_STREAMING);
            if (streaming) {
                kind = s->kind; w = s->out_w; h = s->out_h; stride = s->ring.stride;
            }
        }
        int hfd = -1;
        {
            // the fd table call is outside g_lock; the handle slot is already
            // visible, a frame sent now simply queues on it.
            hfd = LinuxSyscall::KCastInstallFd(p, nslot, f->flags);
        }
        if (hfd < 0) {
            SpinLockGuard g(g_lock);
            if (g_files[nslot].used && g_files[nslot].stream_id == (int)id) {
                memset(&g_files[nslot], 0, sizeof(KFile));
                if (g_files[file].used && g_files[file].handle_refs > 0) g_files[file].handle_refs--;
            }
            return hfd;
        }
        if (streaming) {
            KcastEvent e;
            memset(&e, 0, sizeof(e));
            e.type = KCAST_EV_SIZE; e.id = id; e.kind = kind;
            e.w = w; e.h = h; e.stride = stride;
            push_ev(nslot, e);
        }
        return hfd;
    }
    if (cmd == KCAST_IOC_START) {
        KcastStart st;
        if (UAccess::CopyFromUser(&st, arg, sizeof(st)) != 0) return -14;
        uint32_t fps = st.max_fps;
        if (fps == 0) fps = 30;
        if (fps > 240) fps = 240;
        if (fps < 1) fps = 1;
        uint32_t kind = 0, w = 0, h = 0;
        int win_id = 0;
        bool was_picking = false;
        {
            SpinLockGuard g(g_lock);
            // on a stream handle id 0 means its own stream; starting a running stream only changes the pace.
            if (!st.id) st.id = (uint32_t)g_files[file].stream_id;
            Session* s = find_session_locked(st.id);
            if (s && s->state == S_STREAMING && !s->stopping && file_owns_session_locked(file, s)) {
                s->last_cap_fps = fps;
                return 0;
            }
            if (!s || s->state != S_GRANTED || !file_owns_session_locked(file, s)) {
                if (s && s->state == S_PICKING && s->file == file) was_picking = true;
            } else {
                kind = s->kind;
                win_id = s->win_id;
            }
        }
        (void)was_picking;
        if (!kind) return -22;
        if (kind == KCAST_SCREEN) {
            w = (uint32_t)Graphics::GetWidth();
            h = (uint32_t)Graphics::GetHeight();
        } else {
            Window* win = WindowManager::GetWindow(win_id);
            if (!session_valid_window(win)) {
                clear_granted_session(st.id);
                return -2;
            }
            w = (uint32_t)win->content_w;
            h = (uint32_t)win->content_h;
        }
        if (w == 0 || h == 0) { clear_granted_session(st.id); return -22; }
        Ring ring;
        if (!ring_alloc(&ring, w, h)) { clear_granted_session(st.id); return -12; }
        uint8_t* scratch = nullptr;
        uint32_t scratch_bytes = 0, scratch_pitch = 0;
        if (kind == KCAST_WINDOW) {
            uint32_t sw = (uint32_t)Graphics::GetWidth(), sh = (uint32_t)Graphics::GetHeight();
            scratch_pitch = Graphics::GetPitch();
            if (sw == 0 || sh == 0 || scratch_pitch == 0) {
                ring_free(&ring);
                clear_granted_session(st.id);
                return -12;
            }
            scratch_bytes = scratch_pitch * sh;
            scratch = (uint8_t*)PMM::AllocBytes(scratch_bytes);
            if (!scratch) {
                ring_free(&ring);
                clear_granted_session(st.id);
                return -12;
            }
        }
        bool installed = false;
        {
            SpinLockGuard g(g_lock);
            Session* s = find_session_locked(st.id);
            if (s && s->state == S_GRANTED && file_owns_session_locked(file, s)) {
                s->ring = ring;
                s->out_w = w; s->out_h = h;
                s->scratch = scratch; s->scratch_bytes = scratch_bytes; s->scratch_pitch = scratch_pitch;
                s->last_cap_fps = fps;
                s->last_cap_ms = 0;
                s->next_slot = 0;
                s->seq = 0;
                s->have_frame = false;
                s->last_mask_hash = 0;
                s->last_paint_gen = 0;
                s->npend = 0; s->pend_full = true;
                s->stopping = 0; s->preparing = 0;
                s->state = S_STREAMING;
                installed = true;
            }
        }
        if (!installed) {
            ring_free(&ring);
            free_scratch(&scratch, &scratch_bytes);
            return -22;
        }
        __atomic_add_fetch(&g_streaming_i, 1, __ATOMIC_SEQ_CST);
        ev_size(file, st.id, kind, w, h, ring.stride);
        Graphics::RequestFullRepaint();
        if (kind == KCAST_WINDOW) WindowManager::MarkDirty(win_id);
        return 0;
    }
    if (cmd == KCAST_IOC_STOP) {
        uint32_t id = (uint32_t)arg;
        if (!id) return -22;
        int state = 0;
        {
            SpinLockGuard g(g_lock);
            Session* s = find_session_locked_by_file(id, file);
            if (!s && arg > 0x10000ull) {
                uint32_t pid2 = 0;
                if (UAccess::CopyFromUser(&pid2, arg, 4) == 0 && pid2) {
                    id = pid2;
                    s = find_session_locked_by_file(id, file);
                }
            }
            if (!s) return -2;
            state = s->state;
        }
        if (state == S_PICKING) {
            if (PickerActive()) Picker::Close(2);
            return 0;
        }
        stop_session(id, false, false);
        return 0;
    }
    return -25;
}

}  // namespace KCast

int LinuxSyscall::KCastInstallFd(LinuxProcess* p, int backend, uint32_t flags) {
    if (!p) return -9;
    int idx = AllocFd(p);
    if (idx < 0) return -24;
    LinuxFd* nf = &p->fds[idx];
    fd_clear(nf);
    if (!fd_set_path(nf, "/dev/kcast")) { fd_clear(nf); return -12; }
    nf->flags = flags;
    nf->type = LFD_KCAST;
    nf->backend_fd = backend;
    nf->open = true;
    return idx;
}
