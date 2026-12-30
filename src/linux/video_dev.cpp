// /dev/videoN: see video_dev.h. ioctl arguments are copied into the request by
// the calling thread, in its own address space; the container never touches a
// caller's memory. a call parks restartably and the syscall runs again on the
// wake, like poll.

#include "../fs/pathbuf.h"
#include "video_dev.h"
#include "privacy.h"
#include "linux_syscall.h"
#include "uaccess.h"
#include "ls_internal.h"
#include "../kernel/kld_v4l2.h"
#include "../kernel/heap.h"
#include "../kernel/pmm.h"
#include "../fs/kvfs.h"
#include "../drivers/serial.h"
#include "../drivers/graphics.h"
#include "../drivers/timer.h"
#include "../proc/scheduler.h"
#include "../proc/smp.h"
#include "../proc/spinlock.h"
#include "../kernel/kld_supervisor.h"
#include "../../kld/lx_emul/kimpl/lx_v4l2_proto.h"

extern void LinuxSyscallV4lWake(uint32_t key);

namespace VideoDev {

static bool starts(const char* s, const char* p) { while (*p) if (*s++ != *p++) return false; return true; }
static void strcat(char* d, const char* s) { while (*d) d++; while ((*d++ = *s++)) {} }
static void strcpy(char* d, const char* s) { while ((*d++ = *s++)) {} }

static const uint32_t KEY_PROMPT = 0x200u;
static const uint32_t C_STREAMON = 0x40045612u, C_STREAMOFF = 0x40045613u, C_DQBUF = 0xc0585611u,
                      C_DQEVENT = 0x80885659u, C_REQBUFS = 0xc0145608u, C_CREATE_BUFS = 0xc100565cu,
                      C_G_EXT = 0xc0205647u, C_S_EXT = 0xc0205648u, C_TRY_EXT = 0xc0205649u;

struct OpenFile {
    uint32_t refs;            // atomic fd/dup/fork references
    uint32_t gen;
    uint8_t  node;
    bool     active, streaming, starting, closing, container_closed, stop_sent;
    bool     revoked;         // its program lost the yes: every call fails, the file stays until closed
    bool     has_bufs;        // the frame buffers were made through this file
    uint32_t close_ms;
    Privacy::Who who;         // the program that started the stream
};
static OpenFile g_of[LXV4L_FILES];
static uint32_t g_file_gen;
static uint32_t g_streams;
static int g_streams_i;

// frames a program has mapped, and where the container writes them
struct MapRec { bool used; uint32_t fid, gen, pages, cgen; uint64_t cva; uint64_t* frames; };
static const int MAPS = 128, MAPS_PER_FILE = 32;   // one program never takes every record
static MapRec g_map[MAPS];
static uint32_t g_map_pages;
static const uint32_t MAP_MAX_PAGES = 65536;

static Spinlock g_lock;

static Privacy::Store g_answers("/etc/kurono/camera.conf", "camera");
Privacy::Store& Answers() { return g_answers; }
bool Enabled() { return g_answers.Enabled(); }
bool InUse() { return __atomic_load_n(&g_streams_i, __ATOMIC_ACQUIRE) > 0; }

// take the mapping records of one file away and make sure no picture shows up
// in them again: the container gets other memory in their place first, so also
// a hung or hostile one cannot write to them, then they are blanked.
static void drop_maps(uint32_t fid, uint32_t gen) {
    MapRec take[8];
    for (int n = 8; n == 8;) {
        n = 0;
        {
            SpinLockGuard g(g_lock);
            for (int i = 0; i < MAPS && n < 8; i++) {
                if (!g_map[i].used || g_map[i].fid != fid || g_map[i].gen != gen) continue;
                take[n++] = g_map[i];
                g_map_pages -= g_map[i].pages;
                g_map[i].used = false;
            }
        }
        for (int i = 0; i < n; i++) KldV4l2::CutFrames(take[i].cgen, take[i].cva, take[i].frames, take[i].pages);
        if (n) SMP::BroadcastTlbFlush();
        for (int i = 0; i < n; i++) {
            for (uint32_t k = 0; k < take[i].pages; k++) {
                memset(PMM::PhysToVirt(take[i].frames[k]), 0, 4096);
                PMM::FreeFrame(take[i].frames[k]);
            }
            KernelHeap::Free(take[i].frames);
        }
    }
}

// remember frames before a program sees them. false: they must not be mapped.
static bool track_maps(uint32_t fid, uint32_t gen, const uint64_t* frames, uint32_t pages, uint32_t cgen, uint64_t cva) {
    uint64_t* fr = (uint64_t*)KernelHeap::Alloc(pages * 8);
    if (!fr) return false;
    {
        SpinLockGuard g(g_lock);
        const OpenFile& f = g_of[fid];
        int slot = -1, mine = 0;
        for (int i = 0; i < MAPS; i++) {
            if (!g_map[i].used) slot = i;
            else if (g_map[i].fid == fid && g_map[i].gen == gen) mine++;
        }
        if (slot >= 0 && mine < MAPS_PER_FILE && f.active && f.gen == gen && !f.revoked && !f.container_closed && f.has_bufs &&
            g_map_pages + pages <= MAP_MAX_PAGES) {
            for (uint32_t k = 0; k < pages; k++) { PMM::RetainFrame(frames[k]); fr[k] = frames[k]; }
            g_map[slot] = { true, fid, gen, pages, cgen, cva, fr };
            g_map_pages += pages;
            return true;
        }
    }
    KernelHeap::Free(fr);
    return false;
}

static void finish_stream_locked(uint32_t fid, bool on) {
    OpenFile& f = g_of[fid];
    if (f.streaming == on) return;
    f.streaming = on;
    __atomic_add_fetch(&g_streams_i, on ? 1 : -1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_streams, __atomic_load_n(&g_streams_i, __ATOMIC_SEQ_CST), __ATOMIC_SEQ_CST);
    Graphics::MarkUIDirty();
    SerialLogger::Log(on ? "[camera] in use\r\n" : "[camera] stopped\r\n");
}

void OnClosed(uint32_t fid) {
    if (fid >= LXV4L_FILES) return;
    uint32_t gen = 0;
    {
        SpinLockGuard g(g_lock);
        OpenFile& f = g_of[fid];
        if (!f.active && !f.closing) return;
        gen = f.gen;
        f.container_closed = true;
        f.closing = false;
        if (f.active) finish_stream_locked(fid, false);
        if (f.refs == 0) { f.active = false; f.revoked = false; }
    }
    if (gen) { drop_maps(fid, gen); LinuxSyscallV4lWake(0x100u + fid); }   // after the last blank
}

void OnContainerGone() {
    uint32_t fids[LXV4L_FILES], gens[LXV4L_FILES]; int n = 0;
    {
        SpinLockGuard g(g_lock);
        for (uint32_t i = 0; i < LXV4L_FILES; i++) {
            OpenFile& f = g_of[i];
            if (!f.active) continue;
            f.revoked = true; f.container_closed = true; f.closing = false;
            finish_stream_locked(i, false);
            fids[n] = i; gens[n] = f.gen; n++;
        }
    }
    if (g_answers.Asking()) { g_answers.Cancel(0); LinuxSyscallV4lWake(KEY_PROMPT); }
    for (int i = 0; i < n; i++) {
        drop_maps(fids[i], gens[i]);
        LinuxSyscallV4lWake(0x100u + fids[i]);
    }
}

// end one stream now. the program keeps a dead file and blank frames; the
// container is asked to close and, if it does not, reloaded by Tick().
static void revoke(uint32_t fid, uint32_t gen) {
    {
        SpinLockGuard g(g_lock);
        OpenFile& f = g_of[fid];
        if (!f.active || f.gen != gen || f.revoked || f.container_closed) return;
        f.revoked = true; f.closing = true;
        if (!f.close_ms) f.close_ms = Timer::GetRealMs() | 1u;
    }
    drop_maps(fid, gen);
    KldV4l2::FileClose(fid);
    LinuxSyscallV4lWake(0x100u + fid);
}

// after every change of the switch or an answer: end the streams whose program
// may not see any more. STREAMON marks its file as streaming before it looks at
// the answers, so one of the two always sees the other.
static void recheck(bool all) {
    for (uint32_t i = 0; i < LXV4L_FILES; i++) {
        Privacy::Who w; uint32_t gen;
        {
            SpinLockGuard g(g_lock);
            const OpenFile& f = g_of[i];
            if (!f.active || f.revoked || f.container_closed || (!all && !f.streaming)) continue;
            w = f.who; gen = f.gen;
        }
        if (all || g_answers.Check(w) != Privacy::ALLOW) revoke(i, gen);
    }
}

void SetEnabled(bool on) {
    g_answers.SetEnabled(on);
    if (!on) recheck(true);
    LinuxSyscallV4lWake(KEY_PROMPT);
}
int  AppCount() { return g_answers.Count(); }
bool AppAt(int i, char* path, int cap, int* verdict) { return g_answers.At(i, path, cap, verdict); }
int  SetAppVerdict(const char* path, int verdict, bool authorized) {
    int r = g_answers.SetApp(path, verdict, authorized);
    if (r == 0) { recheck(false); LinuxSyscallV4lWake(KEY_PROMPT); }
    return r;
}
bool SetAppVerdict(const char* path, int verdict) { return SetAppVerdict(path, verdict, true) == 0; }

bool Answer(int choice, uint32_t question) {
    if (!g_answers.Answer(question, choice)) return false;
    recheck(false);
    LinuxSyscallV4lWake(KEY_PROMPT);
    return true;
}

static bool prompt_free(uint32_t) { return !g_answers.Asking(); }

// 0 = this program may see, < 0 refused, 1 = the call waits for the answer (*ret)
static int gate(LinuxProcess* p, Privacy::Who* w, int64_t* ret) {
    if (!Privacy::Describe(p, w)) return -13;
    uint32_t id = 0;
    Privacy::Verdict v = g_answers.Ask(*w, &id);
    if (v != Privacy::ASK) return v;
    if (LinuxSyscall::DriFatalPending(p)) return -4;
    *ret = LinuxSyscall::DriPark(KEY_PROMPT, prompt_free, 11);
    return 1;
}

int PathNode(const char* r) {
    const char* q = nullptr;
    if (starts(r, "/system/dev/video")) q = r + 17;
    else if (starts(r, "/dev/video")) q = r + 10;
    if (!q || *q < '0' || *q > '9' || q[1]) return -1;
    return *q - '0';
}
bool PathIsVideo(const char* r) { return PathNode(r) >= 0; }

static bool fd_valid(const LinuxFd* lfd, uint32_t* fid, uint32_t* gen) {
    uint32_t f = (uint32_t)lfd->backend_fd % LXV4L_FILES;
    SpinLockGuard g(g_lock);
    if (!g_of[f].active || g_of[f].gen != lfd->bgen) return false;
    if (fid) *fid = f;
    if (gen) *gen = g_of[f].gen;
    return true;
}
uint32_t FileGen(int fid) {
    SpinLockGuard g(g_lock);
    if (fid < 0 || fid >= (int)LXV4L_FILES) return 0;
    return g_of[fid].active ? g_of[fid].gen : 0;
}
int Node(const LinuxFd* lfd) {
    uint32_t fid = 0;
    if (!fd_valid(lfd, &fid, nullptr)) return -1;
    return g_of[fid].node;
}

void OnAttach() {}

void OnNodes() {
    int n = KldV4l2::NodeCount();
    for (int i = 0; i < (int)LXV4L_NODES; i++) {
        char dev[] = "/system/dev/video0";
        dev[17] = (char)('0' + i);
        char dir[] = "/system/sys/class/video4linux/video0";
        dir[35] = (char)('0' + i);
        if (i >= n) {
            if (KVFS::Exists(dev)) { KVFS::Unlink(dev); }
            continue;
        }
        if (!KVFS::Exists(dev)) KVFS::CreateFile(dev, 0666);
        KVFSNode* node = KVFS::Resolve(dev);
        if (node) node->type = KVFS_DEVICE;
        char card[34];
        KldV4l2::NodeInfo(i, card, 32);
        int l = (int)strlen(card); card[l] = '\n'; card[l + 1] = 0;
        char f[64], num[8] = "81:0\n";
        num[3] = (char)('0' + i);
        KVFS::Mkdirs(dir);
        strcpy(f, dir); strcat(f, "/name"); KVFS::WriteString(f, card);
        strcpy(f, dir); strcat(f, "/index"); KVFS::WriteString(f, "0\n");
        strcpy(f, dir); strcat(f, "/dev"); KVFS::WriteString(f, num);
        SerialLogger::Log("[camera] /dev/video");
        SerialLogger::LogDec(i);
        SerialLogger::Log(": ");
        SerialLogger::Log(card);
    }
}

// wait for the slot. true with *ret = the result (slot still held), false with
// *ret = what the syscall must return now.
static bool finish(LinuxProcess* p, int slot, uint32_t gen, int64_t* ret) {
    if (KldV4l2::Ready((uint32_t)slot)) { *ret = KldV4l2::Result(slot, gen); return true; }
    if (LinuxSyscall::DriFatalPending(p)) { KldV4l2::TaskGone(p->task); *ret = -4; return false; }
    *ret = LinuxSyscall::DriPark((uint32_t)slot, KldV4l2::Ready, 11);
    return false;
}

int64_t Open(LinuxProcess* p, const char* resolved, uint32_t flags, int* file_out) {
    (void)flags;
    Process* t = p->task;
    if (!t) return -3;
    int node = PathNode(resolved);
    uint32_t gen = 0;
    int slot = KldV4l2::FindByTask(t, &gen);
    int64_t r = 0;
    if (slot < 0) {
        if (!Enabled()) return -13;
        SpinLockGuard g(g_lock);
        uint32_t busy = 0;
        for (uint32_t i = 0; i < LXV4L_FILES; i++)
            if (g_of[i].active || g_of[i].refs || g_of[i].closing) busy |= 1u << i;
        int fid = KldV4l2::FileAlloc((uint32_t)node, busy);
        if (fid < 0) return fid;
        slot = KldV4l2::Claim(t, &gen);
        if (slot < 0) { KldV4l2::FileClose((uint32_t)fid); return slot; }
        if (!KldV4l2::Submit(slot, gen, LXV4L_OP_OPEN, (uint32_t)fid, 0, 0, 0, 0)) {
            KldV4l2::Release(slot, gen);
            KldV4l2::FileClose((uint32_t)fid);
            return -19;
        }
    }
    if (!finish(p, slot, gen, &r)) return r;
    uint32_t fid = 0;
    for (; fid < LXV4L_FILES; fid++) if (KldV4l2::SlotIs(slot, LXV4L_OP_OPEN, fid, 0)) break;
    KldV4l2::Release(slot, gen);
    if (fid >= LXV4L_FILES) return -5;
    if (r < 0) { KldV4l2::FileClose(fid); return r; }
    if (!Enabled()) { KldV4l2::FileClose(fid); return -13; }
    {
        SpinLockGuard g(g_lock);
        OpenFile& f = g_of[fid];
        memset(&f, 0, sizeof(f));
        f.gen = ++g_file_gen; if (!f.gen) f.gen = ++g_file_gen;
        f.refs = 1; f.node = (uint8_t)node; f.active = true;
    }
    *file_out = (int)fid;
    return OPEN_READY;
}

void Retain(const LinuxFd* lfd) {
    uint32_t fid = 0;
    if (!fd_valid(lfd, &fid, nullptr)) return;
    __atomic_add_fetch(&g_of[fid].refs, 1u, __ATOMIC_SEQ_CST);
}

void Close(const LinuxFd* lfd) {
    uint32_t fid = 0, gen = 0;
    if (!fd_valid(lfd, &fid, &gen)) return;
    if (__atomic_sub_fetch(&g_of[fid].refs, 1u, __ATOMIC_SEQ_CST) != 0) return;
    bool need_close = false;
    {
        SpinLockGuard g(g_lock);
        OpenFile& f = g_of[fid];
        if (!f.active || f.gen != gen) return;
        if (f.revoked || f.container_closed) {
            if (f.container_closed) {
                finish_stream_locked(fid, false);
                f.active = false; f.revoked = false; f.closing = false;
            } else {
                f.closing = true;   // wait for the container's closed notice
                if (!f.close_ms) f.close_ms = Timer::GetRealMs() | 1u;
            }
        } else if (f.streaming) {
            f.closing = true; need_close = true;
            if (!f.close_ms) f.close_ms = Timer::GetRealMs() | 1u;
        } else {
            f.active = false; f.closing = true; need_close = true;
        }
    }
    if (need_close) { drop_maps(fid, gen); KldV4l2::FileClose(fid); }
}

uint32_t Readiness(const LinuxFd* lfd) {
    uint32_t fid = 0;
    if (!fd_valid(lfd, &fid, nullptr)) return 0x18u;
    {
        SpinLockGuard g(g_lock);
        OpenFile& f = g_of[fid];
        if (!f.active) return 0x18u;
        if (f.revoked || f.container_closed) return 0x18u;
    }
    uint32_t ev = KldV4l2::FileEvents(fid);
    if (!KldV4l2::FileAlive(fid)) return 0x18u;
    return ev;
}

// the camera runner calls this all the time: answers of programs that ended are
// forgotten, and a container that did not close a file is reloaded.
void Tick() {
    bool asked = g_answers.Asking();
    g_answers.Sweep(true);
    if (asked && !g_answers.Asking()) LinuxSyscallV4lWake(KEY_PROMPT);
    recheck(false);
    uint32_t now = Timer::GetRealMs();
    bool late = false;
    {
        SpinLockGuard g(g_lock);
        for (uint32_t i = 0; i < LXV4L_FILES; i++) {
            const OpenFile& f = g_of[i];
            if (f.active && !f.container_closed && f.close_ms && !f.stop_sent && now - f.close_ms >= 500u) late = true;
        }
    }
    if (!late || KldSupervisor::RequestReload("uvc") != 0) return;
    SerialLogger::Log("[camera] the container did not close a file, reloading it\r\n");
    SpinLockGuard g(g_lock);
    for (uint32_t i = 0; i < LXV4L_FILES; i++) if (g_of[i].close_ms) g_of[i].stop_sent = true;
}

void TaskGone(Process* task) { KldV4l2::TaskGone(task); }

static bool ev_ready(uint32_t key) { return (KldV4l2::FileEvents(key - 0x100u) & 0x1Bu) != 0; }

static bool user_copy(LinuxProcess* p, void* k, uint64_t u, uint32_t n, bool to_user) {
    if (!n) return true;
    (void)p;   // always the calling program, so its own address space is live
    return (to_user ? UAccess::CopyToUser(u, k, n) : UAccess::CopyFromUser(k, u, n)) == 0;
}

// only fixed struct ioctls without caller pointers pass on, plus the translated
// ext controls. compound controls and the other requests are refused.
static bool allowed_cmd(uint32_t c) {
    switch (c) {
    case 0x80685600u: // QUERYCAP
    case 0xc0405602u: // ENUM_FMT
    case 0xc0d05604u: // G_FMT
    case 0xc0d05605u: // S_FMT
    case 0xc0d05640u: // TRY_FMT
    case 0xc0145608u: // REQBUFS
    case 0xc0585609u: // QUERYBUF
    case 0xc058560fu: // QBUF
    case 0xc0585611u: // DQBUF
    case 0x40045612u: // STREAMON
    case 0x40045613u: // STREAMOFF
    case 0xc0cc5615u: // G_PARM
    case 0xc0cc5616u: // S_PARM
    case 0xc050561au: // ENUMINPUT
    case 0xc008561bu: // G_CTRL
    case 0xc008561cu: // S_CTRL
    case 0xc0445624u: // QUERYCTRL
    case 0xc02c5625u: // QUERYMENU
    case 0x80045626u: // G_INPUT
    case 0xc0045627u: // S_INPUT
    case 0xc0205647u: // G_EXT_CTRLS
    case 0xc0205648u: // S_EXT_CTRLS
    case 0xc0205649u: // TRY_EXT_CTRLS
    case 0xc02c564au: // ENUM_FRAMESIZES
    case 0xc034564bu: // ENUM_FRAMEINTERVALS
    case 0xc100565cu: // CREATE_BUFS
    case 0xc058565du: // PREPARE_BUF
    case 0xc040565eu: // G_SELECTION
    case 0xc040565fu: // S_SELECTION
    case 0xc0e85667u: // QUERY_EXT_CTRL
    case 0xc014563bu: // G_CROP
    case 0x4014563cu: // S_CROP
    case 0xc02c563au: // CROPCAP
    case 0x80045643u: // G_PRIORITY
    case 0x40045644u: // S_PRIORITY
    case 0x00005646u: // LOG_STATUS
        return true;
    default:
        return false;
    }
}

static uint32_t rd32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }

// buffers are mmap only and single-planar capture: userptr/dmabuf would let a
// program point vb2 at container memory, and multiplanar carries a planes pointer.
static bool arg_ok(uint32_t cmd, const uint8_t* d) {
    const uint32_t CAP = 1, MMAP = 1;
    switch (cmd) {
    case 0xc0145608u: // REQBUFS: count, type, memory
        return rd32(d + 4) == CAP && rd32(d + 8) == MMAP;
    case 0xc100565cu: // CREATE_BUFS: index, count, memory, format.type
        return rd32(d + 8) == MMAP && rd32(d + 16) == CAP;
    case 0xc0585609u: // QUERYBUF
    case 0xc058560fu: // QBUF
    case 0xc0585611u: // DQBUF
    case 0xc058565du: // PREPARE_BUF
        return rd32(d + 4) == CAP && rd32(d + 60) == MMAP;
    case 0xc0d05604u: // G_FMT
    case 0xc0d05605u: // S_FMT
    case 0xc0d05640u: // TRY_FMT
        return rd32(d + 0) == CAP;
    default:
        return true;
    }
}

static const uint32_t EXT_AT = 64, EXT_MAX = 256;

// note who streams before the container can start, then look at the answers
// once more: see recheck().
static bool stream_starts(uint32_t fid, uint32_t gen, const Privacy::Who& w) {
    {
        SpinLockGuard g(g_lock);
        OpenFile& f = g_of[fid];
        if (!f.active || f.gen != gen || f.revoked || f.container_closed) return false;
        f.who = w;
        if (!f.streaming) f.starting = true;
        finish_stream_locked(fid, true);
    }
    if (g_answers.Check(w) == Privacy::ALLOW) return true;
    revoke(fid, gen);
    return false;
}

int32_t Ioctl(LinuxProcess* p, LinuxFd* lfd, uint32_t cmd, uint64_t arg) {
    Process* t = p->task;
    if (!t) return -3;
    uint32_t fid = (uint32_t)lfd->backend_fd % LXV4L_FILES;
    uint32_t gen = 0, fgen = 0;
    if (!fd_valid(lfd, &fid, &fgen)) return -19;
    {
        SpinLockGuard g(g_lock);
        if (g_of[fid].revoked || g_of[fid].container_closed) return -19;
    }
    if (!KldV4l2::FileAlive(fid)) return -19;
    uint32_t sz = (cmd >> 16) & 0x3FFF, dir = cmd >> 30;
    if (((cmd >> 8) & 0xFF) != 'V' || sz > LXV4L_DATA || !allowed_cmd(cmd)) return -25;
    bool ext = cmd == C_G_EXT || cmd == C_S_EXT || cmd == C_TRY_EXT;
    int64_t r = 0;
    int slot = KldV4l2::FindByTask(t, &gen);
    if (slot < 0) {
        Privacy::Who w;
        if (cmd == C_STREAMON) {
            int g = gate(p, &w, &r);
            if (g) return (int32_t)(g > 0 ? r : g);
        }
        slot = KldV4l2::Claim(t, &gen);
        if (slot < 0) return slot;
        uint8_t* d = KldV4l2::Data(slot);
        memset(d, 0, sz);
        if (!user_copy(p, d, arg, sz, false)) { KldV4l2::Release(slot, gen); return -14; }
        if (!arg_ok(cmd, d)) { KldV4l2::Release(slot, gen); return -22; }
        if (ext) {
            uint32_t count; uint64_t uptr;
            memcpy(&count, d + 4, 4);
            memcpy(&uptr, d + 24, 8);
            if (count > EXT_MAX) { KldV4l2::Release(slot, gen); return -22; }
            if (!user_copy(p, d + EXT_AT, uptr, count * 20, false)) { KldV4l2::Release(slot, gen); return -14; }
            for (uint32_t i = 0; i < count; i++) {
                uint32_t csize; memcpy(&csize, d + EXT_AT + i * 20 + 4, 4);
                if (csize) { KldV4l2::Release(slot, gen); return -22; }
            }
            KldV4l2::SetExt(slot, gen, count, uptr);
            uint64_t kptr = KldV4l2::DataUserVa(slot) + EXT_AT;
            memcpy(d + 24, &kptr, 8);
        }
        if (cmd == C_STREAMON && !stream_starts(fid, fgen, w)) { KldV4l2::Release(slot, gen); return -13; }
        if (cmd == C_REQBUFS) { SpinLockGuard g(g_lock); g_of[fid].has_bufs = false; }
        if (!KldV4l2::Submit(slot, gen, LXV4L_OP_IOCTL, fid, 0, cmd, 0, 0)) {
            KldV4l2::Release(slot, gen);
            return -19;                                 // the container is gone, and with it the file
        }
    }
    if (!finish(p, slot, gen, &r)) return (int32_t)r;
    uint8_t* d = KldV4l2::Data(slot);
    const bool bufs = (cmd == C_REQBUFS && r >= 0 && rd32(d) > 0) || (cmd == C_CREATE_BUFS && r >= 0 && rd32(d + 4) > 0);
    if (r == -11 && (cmd == C_DQBUF || cmd == C_DQEVENT) && !(lfd->flags & 0x800u)) {
        KldV4l2::Release(slot, gen);
        if (LinuxSyscall::DriFatalPending(p)) return -4;
        return (int32_t)LinuxSyscall::DriPark(0x100u + fid, ev_ready, 11);
    }
    if (ext) {
        uint32_t count = EXT_MAX + 1; uint64_t uptr = 0;
        if (KldV4l2::GetExt(slot, gen, &count, &uptr) && count <= EXT_MAX) {
            if (!user_copy(p, d + EXT_AT, uptr, count * 20, true)) r = -14;
            memcpy(d + 4, &count, 4);
            memcpy(d + 24, &uptr, 8);
        } else r = -22;
        if (!user_copy(p, d, arg, sz, true)) r = -14;
    } else if ((dir & 2) && r >= 0) {
        if (!user_copy(p, d, arg, sz, true)) r = -14;
    }
    KldV4l2::Release(slot, gen);
    {
        SpinLockGuard g(g_lock);
        OpenFile& f = g_of[fid];
        if (!f.active || f.gen != fgen) return -19;
        if (bufs) f.has_bufs = true;
        if (cmd == C_STREAMON) {
            if (r < 0 && f.starting) finish_stream_locked(fid, false);
            f.starting = false;
            if (r >= 0 && f.revoked) r = -13;
        } else if (cmd == C_STREAMOFF && r >= 0) finish_stream_locked(fid, false);
    }
    return (int32_t)r;
}

int64_t Mmap(LinuxProcess* p, LinuxFd* lfd, uint64_t len, uint32_t prot, uint32_t flags, uint64_t offset) {
    Process* t = p->task;
    if (!t) return -3;
    if (!len || len > (64ull << 20) || (offset & 4095) || (flags & 0x10) || (flags & 3) != 1 || (prot & 4)) return -22;
    uint32_t fid = (uint32_t)lfd->backend_fd % LXV4L_FILES;
    uint32_t fgen = 0;
    if (!fd_valid(lfd, &fid, &fgen)) return -19;
    {
        SpinLockGuard g(g_lock);
        if (g_of[fid].revoked || g_of[fid].container_closed) return -19;
    }
    if (!KldV4l2::FileAlive(fid)) return -19;
    uint64_t alen = (len + 4095) & ~4095ull, pages = alen / 4096;
    int64_t r = 0;
    uint32_t gen = 0;
    int slot = KldV4l2::FindByTask(t, &gen);
    if (slot < 0) {
        slot = KldV4l2::Claim(t, &gen);
        if (slot < 0) return slot;
        if (!KldV4l2::Submit(slot, gen, LXV4L_OP_MMAP, fid, 0, 0, offset, alen)) {
            KldV4l2::Release(slot, gen);
            return -19;
        }
    }
    if (!finish(p, slot, gen, &r)) return r;
    if (r >= 0) {
        uint64_t* fr = (uint64_t*)KernelHeap::Alloc(pages * 8);
        uint64_t cva = 0; uint32_t cgen = 0;
        int rc = fr ? KldV4l2::MapFrames(slot, gen, fr, pages, &cva, &cgen) : -12;
        // every opener of a camera can ask the driver for any buffer, so only the file that made the buffers
        // gets them: another program would watch along without a question.
        if (rc == 0 && !track_maps(fid, fgen, fr, (uint32_t)pages, cgen, cva)) {
            for (uint64_t k = 0; k < pages; k++) PMM::FreeFrame(fr[k]);
            rc = -13;
        }
        r = rc ? rc : LinuxSyscall::MapForeignFrames(t, 0, alen, prot, flags, fr, pages, 0);   // owns the references
        if (fr) KernelHeap::Free(fr);
    }
    KldV4l2::Release(slot, gen);
    return r;
}

}  // namespace VideoDev
