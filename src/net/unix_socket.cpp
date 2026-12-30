#include "unix_socket.h"
#include "../system/limits.h"
#include "../kernel/heap.h"   // lazily allocated rx rings
#include "../drivers/serial.h"
#include "../proc/scheduler.h"
#include "../proc/spinlock.h"
#include "../linux/dri_dev.h"   // passed dma-bufs: DmabufUnref
#include "../linux/linux_syscall.h"   // diag: name the syscall behind a zero-length read
#include "../drivers/timer.h"
extern bool ls_boot_flag(const char* token);   // linux_syscall.cpp

// file scope, visible to both the anon-namespace ring writers and the
// UnixSocket-namespace setter: a proactive poll-wakeup hook.
static void (*g_data_ready_cb)(int sd) = nullptr;
// does the calling cpu hold the linux layer's global lock (kls)? a send to an in-kernel server
// runs that server's handler on the caller's stack and needs it.
static bool (*g_kls_held_cb)() = nullptr;
// diag (kurono.usocklog=1): log every slot alloc/close and every kernel-server
// peer sever with slot generation, pid, syscall and user rip. a live wayland
// client connection that the compositor sees as closed can then be traced to
// the exact line/process that closed its end. default OFF: a boot emits
// thousands of these.
static bool g_usocklog = false;
static int  g_usocklog_n = 0;
// a close/alloc that matters for the live-connection hunt is always logged
// (small cap), even without the flag: closing either end of a connection whose
// peer is an in-kernel server is exactly the event that killed firefox.
struct SockTrace {
    int  sd, peer, refs, pgen, pinuse;
    uint32_t gen;
    char path[UnixSocket::UNIX_PATH_MAX];
};
static void log_sock_event(const char* tag, const SockTrace& t) {
    SerialLogger::Log("["); SerialLogger::Log(tag); SerialLogger::Log("] sd=");
    SerialLogger::LogDec(t.sd);
    SerialLogger::Log(" gen="); SerialLogger::LogDec((int)t.gen);
    SerialLogger::Log(" peer="); SerialLogger::LogDec(t.peer);
    SerialLogger::Log(" pgen="); SerialLogger::LogDec(t.pgen);
    SerialLogger::Log(" pinuse="); SerialLogger::LogDec(t.pinuse);
    SerialLogger::Log(" refs="); SerialLogger::LogDec(t.refs);
    Process* cp = Scheduler::GetCurrentProcess();
    SerialLogger::Log(" pid="); SerialLogger::LogDec(cp ? (int)cp->pid : -1);
    SerialLogger::Log(" tn="); SerialLogger::Log(Scheduler::GetCurrentProcessName());
    SerialLogger::Log(" sys="); SerialLogger::LogDec((int)LinuxSyscall::CurrentSyscallNr());
    SerialLogger::Log(" ura="); SerialLogger::LogHex64(LinuxSyscall::CurrentSyscallUserRip());
    SerialLogger::Log(" "); SerialLogger::Log(t.path);
    SerialLogger::Log("\r\n");
}

// each socket has a spinlock over its ring, flags and backlog, and g_glock covers
// allocation, bind, listen and lookup. the order is g_glock then socket locks by
// ascending index, and hooks run unlocked.

namespace {

using namespace UnixSocket;

struct Socket;

struct Ring {
    // UNIX_RING_BYTES of ring, allocated the first time the slot is used and kept for reuse.
    // Allocating on first use keeps 64 idle slots from pinning about 4 MB at boot.
    uint8_t* data;
    uint32_t cap;    // bytes of data: 0 = UNIX_RING_BYTES, more for a grown pipe (a power of two)
    uint32_t head;
    uint32_t tail;
    // Inline message-boundary metadata.  For UNIX_SOCK_STREAM we ignore this;
    // for UNIX_SOCK_DGRAM/SEQPACKET each entry is one record.
    struct Frame {
        uint32_t offset;
        uint32_t length;
        bool     busy;      // a peek on another cpu is taking references of its own to the fds in here
        ControlMsg cmsg;
    };
    static const int FRAME_RING = 64;
    // the 64-frame metadata ring is about 51 KB, since each Frame carries a whole ControlMsg,
    // and most sockets never touch it. It is allocated on the first dgram or seqpacket write, or
    // on the first fd-carrying stream write, and freed with the slot. So 64 idle slots do not pin
    // 3.2 MB at boot.
    Frame*   frames;
    uint32_t frame_head;
    uint32_t frame_tail;

    int avail() const { return (int)(head - tail); }
    uint32_t size() const { return cap ? cap : (uint32_t)UNIX_RING_BYTES; }
    int free()  const { return (int)size() - avail(); }
};

struct Socket {
    Spinlock   lk;               // ring, flags, backlog, peer link of THIS socket
    bool       in_use;
    // slot generation: bumped every time alloc_sd_locked() hands this slot out.
    // a close/link logged with a stale generation is a trace of the slot being
    // recycled under a caller that still held the old sd.
    uint32_t   gen;
    SockType   type;
    bool       listening;
    bool       connected;
    bool       bound;
    bool       shutdown_rd;
    bool       shutdown_wr;
    char       path[UNIX_PATH_MAX];
    int        peer_sd;          // -1 if unconnected
    int        backlog[UNIX_MAX_BACKLOG];
    int        backlog_head, backlog_tail;
    Ring       rx;               // bytes the peer has written to *us*
    Credentials creds;            // our peer's creds, captured at connect
    char       creds_exe[128];    // our peer's executable at connect
    Credentials msg_writer;       // writer of the message being delivered
    bool       msg_writer_valid;
    ConnectionCallback on_connect;
    DataCallback       on_data;
    void*              user;
    bool       is_kernel_server;
    Spinlock*  srv_lock;         // an in-kernel server with a lock of its own: see SetServerLock
    NeedKlsCallback srv_need_kls;
    int        refs;             // open-fd refcount. >1 once a socketpair end is
                                 // this is duplicated across fork, so Close only severs the peer and frees the slot
                                 // on the last close. without that, the parent's post-fork close killed its own ipc end.
    bool       no_hup;           // a fifo end that has not had a peer yet
    int        tx_want;          // length of the datagram this end could not queue last: it is writable again when
                                 // that fits. written with both locks of the pair held, 0 = none
};

// the socket table grows in chunks of UNIX_CHUNK slots up to UNIX_MAX_SOCKETS, and
// a chunk is never freed. g_cap is published after the chunk pointer.
static const int UNIX_CHUNK = 64;
struct Chunk {
    Socket     s[UNIX_CHUNK];
    ControlMsg pcm[UNIX_CHUNK];
    bool       pcv[UNIX_CHUNK];
    int        pct[UNIX_CHUNK];
};
Chunk* g_chunks[UNIX_MAX_SOCKETS / UNIX_CHUNK];
int    g_cap = 0;   // published slot count, a multiple of UNIX_CHUNK
inline int cap() { return __atomic_load_n(&g_cap, __ATOMIC_ACQUIRE); }
inline Socket& SK(int i) { return g_chunks[i / UNIX_CHUNK]->s[i % UNIX_CHUNK]; }
Spinlock g_glock;                // table lock, see the block comment above

// lock one socket, or two in index order. the first lock saves irq state, the second rides on it.
struct PairLock {
    Spinlock* a = nullptr;
    Spinlock* b = nullptr;
    uint64_t  fl = 0;
    void lock(int x, int y) {
        if (y < 0 || y >= cap() || y == x) { a = &SK(x).lk; b = nullptr; }
        else if (x < y) { a = &SK(x).lk; b = &SK(y).lk; }
        else            { a = &SK(y).lk; b = &SK(x).lk; }
        a->LockIrqSave(&fl);
        if (b) b->Lock();
    }
    void unlock() {
        if (b) b->Unlock();
        a->UnlockIrqRestore(fl);
    }
};

inline bool in_range(int sd) { return sd >= 0 && sd < cap(); }

// publish one more chunk. g_glock held; the chunk was allocated before the
// (irq-off) table lock was taken. returns false if the table is at its cap.
bool publish_chunk_locked(Chunk* c) {
    int n = g_cap;
    if (n >= UNIX_MAX_SOCKETS) Limits::Full(Limits::UNIXSOCK);
    if (!c || n >= UNIX_MAX_SOCKETS) return false;
    Limits::Used(Limits::UNIXSOCK, (uint32_t)n + UNIX_CHUNK);
    g_chunks[n / UNIX_CHUNK] = c;
    __atomic_store_n(&g_cap, n + UNIX_CHUNK, __ATOMIC_RELEASE);
    return true;
}

Chunk* new_chunk() {
    Chunk* c = (Chunk*)KernelHeap::Alloc(sizeof(Chunk));
    if (c) memset(c, 0, sizeof(Chunk));   // in_use false, no ring, unlocked
    return c;
}

// slot allocation. g_glock held. the slot comes back in_use with refs 1 and every field reset.
int alloc_sd_locked() {
    for (int i = 0; i < g_cap; i++) {
        if (!SK(i).in_use) {
            Socket* s = &SK(i);
            if (s->rx.data && s->rx.size() > (uint32_t)UNIX_RING_BYTES) {   // a grown pipe ring
                KernelHeap::Free(s->rx.data);
                s->rx.data = nullptr;
                s->rx.cap = 0;
            }
            if (!s->rx.data) {
                s->rx.cap = 0;   // what the last user of the slot had grown it to; 64 KB with a cap of 1 MB wrote behind it
                s->rx.data = (uint8_t*)KernelHeap::Alloc(UNIX_RING_BYTES);
                if (!s->rx.data) return -1;   // out of memory: no socket
            }
            uint32_t gen;
            {
                SpinLockGuard g(s->lk);
                s->in_use = true;
                s->gen++;                 // slot recycled: new generation
                gen = s->gen;
                s->type = UNIX_SOCK_STREAM;
                s->listening = false;
                s->connected = false;
                s->bound = false;
                s->shutdown_rd = false;
                s->shutdown_wr = false;
                s->path[0] = 0;
                s->peer_sd = -1;
                s->backlog_head = s->backlog_tail = 0;
                s->rx.head = s->rx.tail = 0;
                s->rx.frame_head = s->rx.frame_tail = 0;
                s->on_connect = nullptr;
                s->on_data = nullptr;
                s->user = nullptr;
                s->is_kernel_server = false;
                s->srv_lock = nullptr;
                s->srv_need_kls = nullptr;
                s->no_hup = false;
                s->tx_want = 0;
                __atomic_store_n(&s->refs, 1, __ATOMIC_RELEASE);
                s->creds = {0, 0, 0};
                s->creds_exe[0] = 0;
                s->msg_writer = {0, 0, 0};
                s->msg_writer_valid = false;
            }
            if (g_usocklog && g_usocklog_n < 4000) {
                g_usocklog_n++;
                SockTrace t = {};
                t.sd = i; t.gen = gen; t.peer = -1; t.pgen = -1; t.pinuse = -1; t.refs = 1;
                log_sock_event("usock-alloc", t);
            }
            return i;
        }
    }
    return -1;
}

bool path_eq(const char* a, const char* b) {
    if (!a || !b) return false;
    // Abstract namespace: leading 0 byte + bounded length.
    if (a[0] == 0 && b[0] == 0) {
        for (int i = 1; i < UNIX_PATH_MAX; i++) {
            if (a[i] != b[i]) return false;
            if (a[i] == 0) return true;
        }
        return true;
    }
    while (*a && *b && *a == *b) { a++; b++; }
    return *a == *b;
}

inline void block_copy(uint8_t* d, const uint8_t* s, int n) {
    // Word-aligned copy when possible; falls back to byte for the tail.
    int i = 0;
    while (i + 7 < n) {
        ((uint64_t*)(d + i))[0] = ((const uint64_t*)(s + i))[0];
        i += 8;
    }
    while (i < n) { d[i] = s[i]; i++; }
}

// unread frames about to be discarded (socket closed, stream drained): the dma-buf references that rode in them
// go back. socket lock held.
// DmabufUnref takes other locks, frees frames and wakes futexes: never under a socket lock. these helpers only
// COLLECT ids (and clear them in the frame, so nothing drops twice); the caller unrefs after it unlocked.
struct DmDrop {
    uint32_t id[64]; int n;
    DmDrop() : n(0) {}
    void flush() { for (int i = 0; i < n; i++) DriDev::DmabufUnref(id[i]); n = 0; }
    ~DmDrop() { flush(); }
};
// the open files of a message nobody takes. only queues them for the heartbeat to close,
// so it may run under a socket lock.
// socks: the sockets in it hold a reference too, taken when it was queued. one in a
// message that died unread was never closed, its other end waited for ever.
static void drop_files(ControlMsg& m, bool socks = false) {
    for (int k = 0; k < m.passed_fd_count && k < UNIX_MAX_PASSED_FD; k++) {
        if (m.passed_file[k]) LinuxSyscall::ScmDrop(m.passed_file[k], socks && m.passed_is_socket[k] ? m.passed_sd[k] : -1);
        m.passed_file[k] = 0;
    }
}
// returns true when every queued frame was emptied of dma-buf ids
static bool collect_frame_dmabufs(Ring& r, DmDrop& d) {
    if (!r.frames) return true;
    for (uint32_t i = r.frame_tail; i != r.frame_head; i++) {
        ControlMsg& fc = r.frames[i % Ring::FRAME_RING].cmsg;
        drop_files(fc);
        for (int k = 0; k < fc.passed_fd_count && k < UNIX_MAX_PASSED_FD; k++) {
            if (!fc.passed_dmabuf[k]) continue;
            if (d.n >= 64) return false;
            d.id[d.n++] = fc.passed_dmabuf[k];
            fc.passed_dmabuf[k] = 0;
        }
    }
    return true;
}

// socket lock held (the ring's owner's). data is kernel memory.
int ring_write(Ring& r, const uint8_t* data, int len, const ControlMsg* cm,
               SockType type) {
    if (len <= 0) return 0;
    // Datagram / seqpacket: if no frame slot is available, fail rather
    // than silently merging into the previous record.
    if (type != UNIX_SOCK_STREAM) {
        if (r.frame_head - r.frame_tail >= Ring::FRAME_RING) return 0;
    }
    // stream: only fd-carrying writes get a frame, and never drop one.
    bool stream_fds = type == UNIX_SOCK_STREAM && cm && cm->passed_fd_count > 0;
    if (stream_fds && r.frame_head - r.frame_tail >= Ring::FRAME_RING) return 0;
    if ((type != UNIX_SOCK_STREAM || stream_fds) && !r.frames) {
        r.frames = (Ring::Frame*)KernelHeap::Alloc(sizeof(Ring::Frame) * Ring::FRAME_RING);
        if (!r.frames) return 0;
    }
    int can = r.free();
    if (can <= 0) return 0;
    if (type != UNIX_SOCK_STREAM) {
        if (len > can) return 0;   // a datagram is whole or EAGAIN, never cut
    } else if (len > can) len = can;
    uint32_t off = r.head % r.size();
    int first = (int)(r.size() - off);
    if (first > len) first = len;
    block_copy(r.data + off, data, first);
    if (len > first) {
        block_copy(r.data, data + first, len - first);
    }
    if (type != UNIX_SOCK_STREAM) {
        uint32_t fi = r.frame_head % Ring::FRAME_RING;
        r.frames[fi].offset = off;
        r.frames[fi].length = (uint32_t)len;
        r.frames[fi].busy = false;
        if (cm) r.frames[fi].cmsg = *cm;
        else    r.frames[fi].cmsg = {};
        r.frame_head++;
    } else if (stream_fds) {
        // stream offset is the absolute byte position: the fds ride with it.
        uint32_t fi = r.frame_head % Ring::FRAME_RING;
        r.frames[fi].offset = r.head;
        r.frames[fi].length = (uint32_t)len;
        r.frames[fi].busy = false;
        r.frames[fi].cmsg = *cm;
        r.frame_head++;
    }
    r.head += (uint32_t)len;
    return len;
}

// socket lock held; out is kernel memory. a plain read that discards in-flight fds cannot close
// them here (Close takes locks): their sds are returned in drop[] for the caller to close after
// it unlocks.
int ring_read(Ring& r, uint8_t* out, int max, ControlMsg* cm, SockType type,
              int* drop, int* ndrop, DmDrop* dd) {
    int avail = r.avail();
    if (avail <= 0) return 0;
    int n = avail;
    int consume = avail;
    if (type == UNIX_SOCK_DGRAM || type == UNIX_SOCK_SEQPACKET) {
        if (!r.frames || r.frame_head == r.frame_tail) return 0;
        uint32_t fi = r.frame_tail % Ring::FRAME_RING;
        int frame_len = (int)r.frames[fi].length;
        n = frame_len < max ? frame_len : max;
        consume = frame_len;     // datagrams discard the truncated tail
        if (cm) *cm = r.frames[fi].cmsg; else drop_files(r.frames[fi].cmsg, true);
        r.frame_tail++;
    } else {
        if (n > max) n = max;
        if (cm) *cm = {};
        // linux semantics: fds arrive with the read holding their first byte,
        // and a read never runs into the next fd-carrying write.
        if (r.frames && r.frame_head != r.frame_tail) {
            uint32_t fi = r.frame_tail % Ring::FRAME_RING;
            int lead = (int)(r.frames[fi].offset - r.tail);
            if (lead <= 0) {
                ControlMsg& fc = r.frames[fi].cmsg;
                if (cm) *cm = fc;
                else {
                    drop_files(fc);
                    // plain read: the fds are discarded - drop their in-flight refs.
                    for (int k = 0; k < fc.passed_fd_count; k++) {
                        if (fc.passed_is_socket[k] && *ndrop < UNIX_MAX_PASSED_FD) drop[(*ndrop)++] = fc.passed_sd[k];
                        if (fc.passed_dmabuf[k] && dd && dd->n < 64) dd->id[dd->n++] = fc.passed_dmabuf[k];   // unref'd by the caller, unlocked
                    }
                }
                r.frame_tail++;
                if (r.frames && r.frame_head != r.frame_tail) {
                    int next = (int)(r.frames[r.frame_tail % Ring::FRAME_RING].offset - r.tail);
                    if (next > 0 && n > next) n = next;
                }
            } else if (n > lead) {
                n = lead;
            }
        }
        consume = n;
    }
    uint32_t off = r.tail % r.size();
    int first = (int)(r.size() - off);
    if (first > n) first = n;
    block_copy(out, r.data + off, first);
    if (n > first) {
        block_copy(out + first, r.data, n - first);
    }
    r.tail += (uint32_t)consume;
    return n;
}

// room for another write: linux-style hysteresis (a quarter ring) so a full
// writer isn't woken for every few bytes the reader drains.
// want: a datagram that has to fit whole (Socket::tx_want)
inline bool ring_room(const Ring& r, int want = 0) {
    return r.free() >= (int)(r.size() / 4) && r.free() >= want &&
           r.frame_head - r.frame_tail < (uint32_t)Ring::FRAME_RING;
}

// does the next read take the fds of a message a peek is still working on?
inline bool tail_busy(const Ring& r, SockType type) {
    if (!r.frames || r.frame_head == r.frame_tail) return false;
    const Ring::Frame& f = r.frames[r.frame_tail % Ring::FRAME_RING];
    return f.busy && (type != UNIX_SOCK_STREAM || (int)(f.offset - r.tail) <= 0);
}

}  // namespace

namespace UnixSocket {

void Init() {
    if (cap() == 0) {
        Chunk* c = new_chunk();
        SpinLockGuard gg(g_glock);
        if (!(g_cap == 0 && publish_chunk_locked(c)) && c) KernelHeap::Free(c);
    }
    for (int i = 0; i < cap(); i++) SK(i).in_use = false;
    SerialLogger::Log("UnixSocket: AF_UNIX subsystem ready, ");
    SerialLogger::LogDec(cap());
    SerialLogger::Log(" sd slots, grows to ");
    SerialLogger::LogDec(UNIX_MAX_SOCKETS);
    SerialLogger::Log("\r\n");
}

// the setter is in the UnixSocket namespace, as the header declares it.
// g_data_ready_cb is the file static defined at the top of this file.
void SetDataReadyHook(void (*cb)(int sd)) { g_data_ready_cb = cb; }
void SetKlsHeldHook(bool (*cb)()) { g_kls_held_cb = cb; }

// make sure at least `want` slots are free, adding chunks while the table is
// below its cap. runs before g_glock is taken (the heap must not be entered
// with the irq-off table lock held).
static void ensure_free_slots(int want) {
    for (int round = 0; round < UNIX_MAX_SOCKETS / UNIX_CHUNK; round++) {
        int n = cap(), used = 0;
        for (int i = 0; i < n; i++) if (SK(i).in_use) used++;
        if (n - used >= want || n >= UNIX_MAX_SOCKETS) return;
        Chunk* c = new_chunk();
        if (!c) return;
        bool ok;
        {
            SpinLockGuard gg(g_glock);
            ok = (g_cap == n) && publish_chunk_locked(c);
        }
        if (!ok) KernelHeap::Free(c);   // another cpu grew it first: re-check
        else {
            SerialLogger::Log("[unixsock] table grown to ");
            SerialLogger::LogDec(n + UNIX_CHUNK);
            SerialLogger::Log(" slots\r\n");
        }
    }
}

// the 64 KB ring of the next free slot is allocated here, before the table lock (which is irq-off)
// is taken; alloc_sd_locked still allocates itself if another cpu took that slot first.
static void prealloc_ring(int nth = 0) {
    ensure_free_slots(nth + 1);
    for (int i = 0; i < cap(); i++) {
        if (SK(i).in_use) continue;
        if (nth-- > 0) continue;
        if (SK(i).rx.data) return;     // that free slot is ready
        uint8_t* d = (uint8_t*)KernelHeap::Alloc(UNIX_RING_BYTES);
        if (!d) return;
        SpinLockGuard gg(g_glock);
        if (!SK(i).rx.data) SK(i).rx.data = d; else KernelHeap::Free(d);
        return;
    }
}

int Create(SockType type) {
    prealloc_ring();
    SpinLockGuard gg(g_glock);
    int sd = alloc_sd_locked();
    if (sd < 0) return -1;
    SK(sd).type = type;
    return sd;
}

int Bind(int sd, const char* path) {
    if (!in_range(sd) || !path) return -1;
    SpinLockGuard gg(g_glock);
    Socket& s = SK(sd);
    SpinLockGuard g(s.lk);
    if (!s.in_use) return -1;
    int i = 0;
    // abstract names start with a 0 byte: keep copying past it, the break
    // below ends the name at the next 0.
    while (i < UNIX_PATH_MAX - 1) {
        s.path[i] = path[i];
        if (path[i] == 0 && i > 0) break;
        i++;
    }
    s.path[UNIX_PATH_MAX - 1] = 0;
    s.bound = true;
    return 0;
}

int Listen(int sd, int backlog) {
    (void)backlog;
    if (!in_range(sd)) return -1;
    SpinLockGuard gg(g_glock);
    Socket& s = SK(sd);
    SpinLockGuard g(s.lk);
    if (!s.in_use || !s.bound) return -1;
    s.listening = true;
    return 0;
}

// g_glock held.
static int lookup_locked(const char* path) {
    for (int i = 0; i < cap(); i++) {
        if (SK(i).in_use && SK(i).listening &&
            path_eq(SK(i).path, path)) return i;
    }
    return -1;
}

int Lookup(const char* path) {
    SpinLockGuard gg(g_glock);
    return lookup_locked(path);
}

int Connect(int sd, const char* path) {
    if (!in_range(sd) || !path) return -1;
    prealloc_ring();
    int srv, accept_sd;
    ConnectionCallback on_conn; void* user; bool wake_listener = false;
    {
        // the whole connect runs under the table lock: the listener cannot be closed and its
        // slot reused between the lookup and the link.
        SpinLockGuard gg(g_glock);
        if (!SK(sd).in_use) return -1;
        srv = lookup_locked(path);
        if (srv < 0) return -111;          // ECONNREFUSED
        Socket& server = SK(srv);

        // an in-kernel server (pulse, dbus, wayland) takes the connection in its on_connect
        // callback and never calls Accept(), so it must not be queued in the backlog,
        // which only has 16 slots. only a listener that accepts gets the backlog.
        const bool takes_in_callback = server.is_kernel_server && server.on_connect;
        // its client table is the one on_data works on under the linux layer's lock; a
        // connect without the lock could be handed a record that a drop on another cpu
        // was still freeing. the caller retries holding kls, like a send.
        if (takes_in_callback && g_kls_held_cb && !g_kls_held_cb()) return UNIX_NEED_KLS;
        // Reject early if the backlog is full so we don't leak an accept slot.
        int next = (server.backlog_head + 1) % UNIX_MAX_BACKLOG;
        if (!takes_in_callback && next == server.backlog_tail) return -11;       // EAGAIN

        accept_sd = alloc_sd_locked();
        if (accept_sd < 0) return -1;
        Socket& as = SK(accept_sd);
        Socket& cs = SK(sd);
        // the accepted socket is private until it is linked below; the client end and the
        // listener's backlog change under their locks.
        {
            SpinLockGuard ag(as.lk);
            as.type    = server.type;
            as.connected = true;
            as.peer_sd = sd;
            for (int i = 0; i < UNIX_PATH_MAX; i++) as.path[i] = server.path[i];
            // an in-kernel server's accepted connection inherits its data handler and flag, so
            // a client's writes drive the server. without that firefox's get_registry sits unread.
            as.is_kernel_server = server.is_kernel_server;
            as.srv_lock         = server.srv_lock;
            as.srv_need_kls     = server.srv_need_kls;
            as.on_data          = server.on_data;
            as.user             = server.user;
            // stamp the connector's identity on the server-side end so an in-kernel
            // server (wayland) can resolve which process owns a client via
            // GetPeerCred - connect runs in the connecting task's syscall context,
            // so the current process IS the peer.
            Process* cur = Scheduler::GetCurrentProcess();
            as.creds.pid = cur ? cur->pid : 0;
            as.creds.lpid = LinuxSyscall::PidOfTask(as.creds.pid);
            as.creds.uid = 1000;
            as.creds.gid = 1000;
            LinuxProcess* lp = LinuxSyscall::Current();
            if (lp && lp->task == cur) { as.creds.uid = lp->uid; as.creds.gid = lp->gid; }
            as.creds_exe[0] = 0;
            if (cur) {
                int k = 0;
                while (k < (int)sizeof(as.creds_exe) - 1 && cur->exe_path[k]) {
                    as.creds_exe[k] = cur->exe_path[k]; k++;
                }
                as.creds_exe[k] = 0;
            }
        }
        {
            PairLock pl; pl.lock(sd, srv);
            cs.connected = true;
            cs.peer_sd = accept_sd;
            cs.type    = server.type;
            if (!takes_in_callback) {
                server.backlog[server.backlog_head] = accept_sd;
                server.backlog_head = next;
                // sched=2: a user-space listener parked in poll/accept is woken by the
                // connect instead of finding it at its timer backstop (the old mode
                // relied on the backstop; unchanged there).
                wake_listener = Scheduler::SchedV2();
            }
            pl.unlock();
        }
        on_conn = server.on_connect; user = server.user;
    }
    if (wake_listener && g_data_ready_cb) g_data_ready_cb(srv);
    if (on_conn) on_conn(srv, accept_sd, user);
    return 0;
}

int Accept(int sd, char* peer_path, int peer_path_len) {
    if (!in_range(sd)) return -1;
    Socket& s = SK(sd);
    SpinLockGuard g(s.lk);
    if (!s.in_use || !s.listening) return -1;
    if (s.backlog_head == s.backlog_tail) return -11;   // EAGAIN
    int new_sd = s.backlog[s.backlog_tail];
    s.backlog_tail = (s.backlog_tail + 1) % UNIX_MAX_BACKLOG;
    if (peer_path && peer_path_len > 0) {
        int i = 0;
        while (i < peer_path_len - 1 && s.path[i]) {
            peer_path[i] = s.path[i]; i++;
        }
        peer_path[i] = 0;
    }
    return new_sd;
}

int Pair(SockType type, int* sd0, int* sd1) {
    if (!sd0 || !sd1) return -1;
    prealloc_ring(0); prealloc_ring(1);
    SpinLockGuard gg(g_glock);
    int a = alloc_sd_locked();
    if (a < 0) return -1;
    int b = alloc_sd_locked();
    if (b < 0) {
        SpinLockGuard g(SK(a).lk);
        SK(a).in_use = false;
        return -1;
    }
    PairLock pl; pl.lock(a, b);
    SK(a).type = type; SK(b).type = type;
    SK(a).connected = SK(b).connected = true;
    SK(a).peer_sd = b;
    SK(b).peer_sd = a;
    SK(a).creds = {0, 0, 0};
    SK(b).creds = {0, 0, 0};
    pl.unlock();
    *sd0 = a; *sd1 = b;
    return 0;
}

int Repeer(int sd) {
    if (!in_range(sd)) return -1;
    prealloc_ring(0);
    SpinLockGuard gg(g_glock);
    if (!SK(sd).in_use || SK(sd).peer_sd >= 0) return -1;
    int b = alloc_sd_locked();
    if (b < 0) return -1;
    PairLock pl; pl.lock(sd, b);
    SK(b).type = SK(sd).type;
    SK(b).connected = SK(sd).connected = true;
    SK(sd).peer_sd = b;
    SK(b).peer_sd = sd;
    SK(sd).shutdown_rd = SK(sd).shutdown_wr = false;
    SK(sd).no_hup = false;
    SK(b).creds = {0, 0, 0};
    pl.unlock();
    return b;
}

void SetNoHup(int sd) {
    if (!in_range(sd)) return;
    SpinLockGuard g(SK(sd).lk);
    if (SK(sd).in_use) SK(sd).no_hup = true;
}

// pending ancillary for in-kernel servers: the message a server's on_data is
// parsing right now may have carried SCM_RIGHTS fds (e.g. a wl_shm pool fd). We
// stash the ControlMsg here so the handler can pull it via TakePendingControl()
// during the synchronous on_data call. only in-kernel servers use these and their
// sends run under the linux layer's global lock.
#define PCM(i) (g_chunks[(i) / UNIX_CHUNK]->pcm[(i) % UNIX_CHUNK])   // chunked
#define PCV(i) (g_chunks[(i) / UNIX_CHUNK]->pcv[(i) % UNIX_CHUNK])
// this counts how many of a pending message's passed fds were already handed out.
// one sendmsg can carry many SCM_RIGHTS fds, so each create_pool takes the next.
#define PCT(i) (g_chunks[(i) / UNIX_CHUNK]->pct[(i) % UNIX_CHUNK])

// hand what a send queued for an in-kernel server to its on_data, outside every socket lock.
static void drain_kernel_server(int peer, const ControlMsg& cm) {
    Socket& ps = SK(peer);
    DataCallback od; void* user; SockType ty; Spinlock* own;
    {
        SpinLockGuard g(ps.lk);
        if (!ps.in_use) return;
        od = ps.on_data; user = ps.user; ty = ps.type; own = ps.srv_lock;
    }
    // held from the ring to the handler, so two senders cannot hand their bytes over in the wrong order
    struct Own { Spinlock* l; Own(Spinlock* x) : l(x) { if (l) l->Lock(); } ~Own() { if (l) l->Unlock(); } } hold(own);
    if (!od) return;
    {
        SpinLockGuard g(ps.lk);
        ps.msg_writer = cm.writer_creds;
        ps.msg_writer_valid = cm.writer_valid;
    }
    // a kernel server peer can have a garbage on_data pointer (3, for example). This indirect
    // call would then jump into nothing, so a handler below 0x1000 is skipped.
    if ((uint64_t)(uintptr_t)od < 0x1000ULL) {
        SerialLogger::Log("[sc] BAD on_data peer="); SerialLogger::LogDec(peer);
        SerialLogger::Log("\r\n");
        {
            SpinLockGuard g(ps.lk);
            ps.msg_writer_valid = false;
        }
        return;
    }
    // expose ancillary (passed fds / resolved shm) to the handler.
    if (cm.passed_fd_count > 0) {
        PCM(peer)       = cm;
        PCV(peer) = true;
        PCT(peer) = 0;   // hand out fds one at a time
    }
    // Drain into the kernel-side handler a span at a time: copy out of the ring under the
    // socket lock, call the handler without it.
    static const int CHUNK = 8192;
    uint8_t scratch[CHUNK];
    if (ty == UNIX_SOCK_STREAM) {
        for (;;) {
            int n;
            DmDrop dmd;
            bool finished = false;
            {
                SpinLockGuard g(ps.lk);
                n = ps.rx.avail();
                if (n <= 0) {
                    // Drain stale frame metadata so it doesn't accumulate.
                    bool all = collect_frame_dmabufs(ps.rx, dmd);
                    if (all) { if (ps.rx.frames) ps.rx.frame_tail = ps.rx.frame_head; finished = true; }
                    n = 0;
                }
                if (n > 0) {
                if (n > CHUNK) n = CHUNK;
                uint32_t off = ps.rx.tail % ps.rx.size();
                int contig = (int)(ps.rx.size() - off);
                if (n > contig) n = contig;
                block_copy(scratch, ps.rx.data + off, n);
                ps.rx.tail += (uint32_t)n;
                }
            }
            dmd.flush();      // unlocked
            if (finished) break;
            if (n > 0) od(peer, scratch, n, user);
        }
    } else {
        int got;
        int dropd[UNIX_MAX_PASSED_FD]; int nd = 0;
        DmDrop dmd2;
        {
            SpinLockGuard g(ps.lk);
            got = ring_read(ps.rx, scratch, 2048, nullptr, ty, dropd, &nd, &dmd2);
        }
        dmd2.flush();
        if (got > 0) od(peer, scratch, got, user);
    }
    // dma-buf references the handler did not take (a message whose request never
    // asked for the fd, or a second fd in one send): the queue would have dropped
    // them, so drop them here. the handler took [0, PCT) and OWNS those.
    //
    if (PCV(peer)) {
        ControlMsg& p = PCM(peer);
        for (int k = PCT(peer); k < p.passed_fd_count && k < UNIX_MAX_PASSED_FD; k++) {
            if (p.passed_dmabuf[k]) DriDev::DmabufUnref(p.passed_dmabuf[k]);
            if (p.passed_file[k]) { LinuxSyscall::ScmDrop(p.passed_file[k]); p.passed_file[k] = 0; }
            // an fd the handler did not take (a second fd in one send, or an
            // fd on a request that takes none) must give its shm pin back too.
            if (p.passed_shm_pin[k]) LinuxSyscall::ShmUnpinPin(p.passed_shm_slot[k], p.passed_shm_pin[k]);
        }
    }
    PCV(peer) = false;
    {
        SpinLockGuard g(ps.lk);
        ps.msg_writer_valid = false;
    }
}

// shared write core: enqueue to the peer ring and, for an in-kernel server peer, drive its on_data
// handler with the ancillary made available for this delivery. buf is kernel memory.
static int send_core(int sd, const void* buf, int len, const ControlMsg& cm) {
    for (int attempt = 0; attempt < 16; attempt++) {
        if (!in_range(sd)) return -32;   // EPIPE
        Socket& s = SK(sd);
        int hint = __atomic_load_n(&s.peer_sd, __ATOMIC_ACQUIRE);
        DmDrop ksd;             // destroyed after the explicit pl.unlock() of every exit: unref runs unlocked
        // a server with its own lock says itself whether these bytes need the big one; asked
        // before the socket locks are taken, its lock comes first.
        bool free_of_kls = false;
        if (in_range(hint) && g_kls_held_cb && !g_kls_held_cb() && cm.passed_fd_count == 0) {
            NeedKlsCallback nk = __atomic_load_n(&SK(hint).srv_need_kls, __ATOMIC_ACQUIRE);
            free_of_kls = nk && !nk(hint, (const uint8_t*)buf, len);
        }
        PairLock pl; pl.lock(sd, hint);
        if (!s.in_use || !s.connected) { pl.unlock(); return -32; }
        if (s.peer_sd != hint) { pl.unlock(); continue; }   // the link changed under us: look again
        if (s.shutdown_wr) { pl.unlock(); return -32; }
        if (!in_range(hint) || !SK(hint).in_use) { pl.unlock(); return -32; }
        Socket& ps = SK(hint);
        if (ps.shutdown_rd) { pl.unlock(); return -32; }
        const bool ksrv = ps.is_kernel_server;
        // it could never fit, waiting for room would last for ever
        if (s.type != UNIX_SOCK_STREAM && len > (int)ps.rx.size()) { pl.unlock(); return -90; }   // EMSGSIZE
        // A dma-buf fd passed to an in-kernel server, such as the wayland server's
        // zwp_linux_dmabuf_v1, rides as its registry id in the control message, the same as for a user
        // receiver. The in-flight reference goes to the handler through TakePendingControl. Whatever
        // the handler does not take is released by drain_kernel_server.
        const ControlMsg* use = &cm;
        if (ksrv && ps.on_data && !(free_of_kls && ps.srv_lock) && g_kls_held_cb && !g_kls_held_cb()) { pl.unlock(); return UNIX_NEED_KLS; }
        // a passed socket stays referenced while in flight: the sender may close its
        // copy before the receiver installs it. recvmsg adopts the ref. taken BEFORE the
        // bytes become visible, so a receiver on another cpu can never adopt a ref that
        // does not exist yet.
        if (!ksrv)
            for (int k = 0; k < cm.passed_fd_count; k++)
                if (cm.passed_is_socket[k]) Retain(cm.passed_sd[k]);
        // an in-kernel server gets its dma-bufs with this very delivery (TakePendingControl) and owns them then: the
        // queued copy must not name them too, or draining the queue drops a reference the compositor holds.
        ControlMsg qcm = *use;
        if (ksrv && ps.on_data) for (int k = 0; k < UNIX_MAX_PASSED_FD; k++) {
            qcm.passed_dmabuf[k] = 0;
            qcm.passed_file[k] = 0;
            qcm.passed_shm_pin[k] = 0;
            qcm.passed_shm_slot[k] = 0;
            qcm.passed_shm_ro[k] = false;
        }
        int w = ring_write(ps.rx, (const uint8_t*)buf, len, &qcm, s.type);
        if (s.type != UNIX_SOCK_STREAM) s.tx_want = w > 0 ? 0 : len;
        const bool has_handler = ksrv && ps.on_data;
        pl.unlock();
        if (w <= 0) {
            if (!ksrv)
                for (int k = 0; k < cm.passed_fd_count; k++)
                    if (cm.passed_is_socket[k]) Close(cm.passed_sd[k]);   // nothing was queued: undo
            if (len > 0) return -11;  // EAGAIN
            return 0;
        }
        if (has_handler && w > 0) {
            drain_kernel_server(hint, *use);
        } else if (w > 0 && !ksrv && g_data_ready_cb) {
            // data for a user peer sits in its rx ring until it is polled or received.
            // Wake any poll waiter parked on it right away. A kernel server peer was drained
            // synchronously above, so it has no poller to wake.
            g_data_ready_cb(hint);
        }
        return w;
    }
    return -32;
}

static void fill_writer(ControlMsg& cm) {
    Process* w = Scheduler::GetCurrentProcess();
    if (!w) return;
    cm.writer_valid = true;
    cm.writer_creds.pid = w->pid;
    cm.writer_creds.uid = 1000;
    cm.writer_creds.gid = 1000;
    LinuxProcess* lp = LinuxSyscall::Current();
    if (lp && lp->task == w) { cm.writer_creds.uid = lp->uid; cm.writer_creds.gid = lp->gid; }
}

int Send(int sd, const void* buf, int len, int flags,
         const int* pass_fds, int n_fds) {
    (void)flags;
    if (!in_range(sd)) return -32;
    ControlMsg cm = {};
    if (pass_fds && n_fds > 0) {
        if (n_fds > UNIX_MAX_PASSED_FD) n_fds = UNIX_MAX_PASSED_FD;
        for (int i = 0; i < n_fds; i++) cm.passed_fds[i] = pass_fds[i];
        cm.passed_fd_count = n_fds;
    }
    cm.creds_valid = true;
    cm.peer_creds  = SK(sd).creds;
    fill_writer(cm);
    return send_core(sd, buf, len, cm);
}

int SendMsg(int sd, const void* buf, int len, int flags, const ControlMsg* cmin) {
    (void)flags;
    if (!in_range(sd)) return -32;
    ControlMsg cm = cmin ? *cmin : ControlMsg{};
    cm.creds_valid = true;
    cm.peer_creds  = SK(sd).creds;
    fill_writer(cm);
    return send_core(sd, buf, len, cm);
}

int PeerSd(int sd) {
    if (!in_range(sd)) return -1;
    SpinLockGuard g(SK(sd).lk);
    return SK(sd).in_use ? SK(sd).peer_sd : -1;
}

// diag: kurono.usocklog=1 (see the flag comment at the top of the file).
void SetVerboseLog(bool on) { g_usocklog = on; }

// diag: current slot generation, 0 if the slot is not live. a caller that
// remembers an sd across a wait can check this to notice a recycled slot.
int Gen(int sd) {
    if (!in_range(sd)) return 0;
    SpinLockGuard g(SK(sd).lk);
    return SK(sd).in_use ? (int)SK(sd).gen : 0;
}

// diag: slot refcount, -1 when the slot is not live. a wayland client's server
// end read as refs>1 at drop means the sever was deferred to the last owner.
int Refs(int sd) {
    if (!in_range(sd)) return -1;
    Socket& s = SK(sd);
    SpinLockGuard g(s.lk);
    return s.in_use ? (int)__atomic_load_n(&s.refs, __ATOMIC_ACQUIRE) : -1;
}

// diag: one locked snapshot of the fields that decide "the peer hung up", for
// the wayland liveness probe (a spurious drop tears the proxy's connection).
void SockState(int sd, int* peer, int* connected, int* shutdown_wr,
               int* shutdown_rd, int* in_use) {
    *peer = -2; *connected = -1; *shutdown_wr = -1; *shutdown_rd = -1; *in_use = -1;
    if (!in_range(sd)) return;
    SpinLockGuard g(SK(sd).lk);
    const Socket& s = SK(sd);
    *in_use = s.in_use ? 1 : 0;
    *connected = s.connected ? 1 : 0;
    *shutdown_wr = s.shutdown_wr ? 1 : 0;
    *shutdown_rd = s.shutdown_rd ? 1 : 0;
    *peer = s.peer_sd;
}

bool IsStream(int sd) {
    if (!in_range(sd)) return true;
    return SK(sd).type == UNIX_SOCK_STREAM;
}

bool NeedsKlsToSend(int sd) {
    if (!in_range(sd)) return false;
    Socket& s = SK(sd);
    int hint = __atomic_load_n(&s.peer_sd, __ATOMIC_ACQUIRE);
    if (!in_range(hint)) return false;
    PairLock pl; pl.lock(sd, hint);
    bool r = s.in_use && s.peer_sd == hint && SK(hint).is_kernel_server && SK(hint).on_data;
    pl.unlock();
    return r;
}

bool TakePendingControl(int sd, ControlMsg* out) {
    if (!in_range(sd)) return false;
    if (!PCV(sd)) return false;
    ControlMsg& p = PCM(sd);
    int t = PCT(sd);
    // a message with fds is consumed one fd per call so consecutive create_pool
    // requests in the same send each get their own memfd. a creds-only message
    // (no fds) is returned once as before.
    if (p.passed_fd_count > 0) {
        if (t >= p.passed_fd_count) { PCV(sd) = false; return false; }
        if (out) {
            ControlMsg one = {};
            one.passed_fd_count     = 1;
            one.passed_fds[0]       = p.passed_fds[t];
            one.passed_shm_base[0]  = p.passed_shm_base[t];
            one.passed_shm_size[0]  = p.passed_shm_size[t];
            one.passed_shm_slot[0]  = p.passed_shm_slot[t];
            one.passed_shm_pin[0]   = p.passed_shm_pin[t];
            one.passed_shm_ro[0]    = p.passed_shm_ro[t];
            one.passed_sd[0]        = p.passed_sd[t];
            one.passed_is_socket[0] = p.passed_is_socket[t];
            one.passed_dmabuf[0]    = p.passed_dmabuf[t];
            one.creds_valid         = p.creds_valid;
            one.peer_creds          = p.peer_creds;
            *out = one;
        }
        // a server in the kernel uses the pages, the socket or the dma-buf, never the file
        if (p.passed_file[t]) { LinuxSyscall::ScmDrop(p.passed_file[t]); p.passed_file[t] = 0; }
        PCT(sd) = t + 1;
        if (PCT(sd) >= p.passed_fd_count) PCV(sd) = false;
        return true;
    }
    if (out) *out = p;
    PCV(sd) = false;
    return true;
}

bool TakePendingControlKeep(int sd, ControlMsg* out) {
    if (!in_range(sd)) return false;
    if (!PCV(sd)) return false;
    ControlMsg& p = PCM(sd);
    int t = PCT(sd);
    if (p.passed_fd_count > 0) {
        if (t >= p.passed_fd_count) { PCV(sd) = false; return false; }
        if (out) {
            ControlMsg one = {};
            one.passed_fd_count     = 1;
            one.passed_fds[0]       = p.passed_fds[t];
            one.passed_shm_base[0]  = p.passed_shm_base[t];
            one.passed_shm_size[0]  = p.passed_shm_size[t];
            one.passed_shm_slot[0]  = p.passed_shm_slot[t];
            one.passed_shm_pin[0]   = p.passed_shm_pin[t];
            one.passed_shm_ro[0]    = p.passed_shm_ro[t];
            one.passed_sd[0]        = p.passed_sd[t];
            one.passed_is_socket[0] = p.passed_is_socket[t];
            one.passed_dmabuf[0]    = p.passed_dmabuf[t];
            one.creds_valid         = p.creds_valid;
            one.peer_creds          = p.peer_creds;
            // a socket rides as passed_sd/passed_is_socket; a plain open file keeps its ScmFile handle for the forward
            if (!p.passed_is_socket[t]) {
                one.passed_file[0] = p.passed_file[t];
                p.passed_file[t] = 0;
            }
            *out = one;
        }
        if (p.passed_file[t]) { LinuxSyscall::ScmDrop(p.passed_file[t]); p.passed_file[t] = 0; }
        PCT(sd) = t + 1;
        if (PCT(sd) >= p.passed_fd_count) PCV(sd) = false;
        return true;
    }
    if (out) *out = p;
    PCV(sd) = false;
    return true;
}

void DropFiles(ControlMsg& m) { drop_files(m); }

// buf is kernel memory (the linux layer bounces user buffers).
int Recv(int sd, void* buf, int len, int flags, ControlMsg* cmsg) {
    const bool peek = (flags & 2) != 0;   // MSG_PEEK: read without consuming
    if (!in_range(sd)) return -1;
    Socket& s = SK(sd);
    int wake = -1, drop[UNIX_MAX_PASSED_FD], nd = 0, ret;
    int peer_snap = -2, shrd_snap = -1, conn_snap = -1, type_snap = -1;
    DmDrop rdd;
    bool peek_fds = false;
    uint32_t peek_fi = 0;
    for (;; __builtin_ia32_pause()) {
        SpinLockGuard g(s.lk);
        if (!s.in_use) return -1;
        if (tail_busy(s.rx, s.type)) continue;   // a peek on another cpu has the fds for a moment
        if (s.shutdown_rd && s.rx.avail() <= 0) {
            // shutdown(SHUT_RD) stops later data, not what the peer queued before
            // it: a recv drains the ring first and answers eof only once it is
            // empty, as linux does (stream, dgram and seqpacket alike). answering
            // 0 with bytes still queued was the proxy's fatal read.
            static int s_rd = 0;
            if (s_rd < 8) {
                s_rd++;
                Process* cp = Scheduler::GetCurrentProcess();
                SerialLogger::Log("[unixeof-shrd] sd="); SerialLogger::LogDec(sd);
                SerialLogger::Log(" len="); SerialLogger::LogDec(len);
                SerialLogger::Log(" avail="); SerialLogger::LogDec((int)s.rx.avail());
                SerialLogger::Log(" pid="); SerialLogger::LogDec(cp ? (int)cp->pid : -1);
                SerialLogger::Log("\r\n");
            }
            return 0;
        }
        const int want = in_range(s.peer_sd) ? __atomic_load_n(&SK(s.peer_sd).tx_want, __ATOMIC_ACQUIRE) : 0;
        bool was_full = !ring_room(s.rx, want);
        int avail_snap = s.rx.avail();
        uint32_t keep_tail = s.rx.tail, keep_ftail = s.rx.frame_tail;
        ControlMsg peek_cm;
        ControlMsg* cm_out = (peek && !cmsg) ? &peek_cm : cmsg;
        int n = ring_read(s.rx, (uint8_t*)buf, len, cm_out, s.type, drop, &nd, &rdd);
        if (peek) {
            s.rx.tail = keep_tail; s.rx.frame_tail = keep_ftail;
            // the message keeps its references, the peek needs some of its own, and those can not be
            // taken under this lock: the fds are out of the message until that is done
            if (cmsg && n > 0 && cmsg->passed_fd_count > 0) {
                peek_fi = keep_ftail % Ring::FRAME_RING;
                s.rx.frames[peek_fi].cmsg.passed_fd_count = 0;
                s.rx.frames[peek_fi].busy = true;
                peek_fds = true;
            }
        }
        if (n == 0 && avail_snap > 0 && len > 0) {
            // impossible: bytes were readable yet the read returned nothing.
            // name the ring/frame state (the wayland ping-pong then repeats).
            static int s_bad = 0;
            if (s_bad < 16) {
                s_bad++;
                SerialLogger::Log("[rxbad] sd="); SerialLogger::LogDec(sd);
                SerialLogger::Log(" len="); SerialLogger::LogDec(len);
                SerialLogger::Log(" ty="); SerialLogger::LogDec((int)s.type);
                SerialLogger::Log(" avail="); SerialLogger::LogDec(avail_snap);
                SerialLogger::Log(" fh="); SerialLogger::LogDec((int)s.rx.frame_head);
                SerialLogger::Log(" ft="); SerialLogger::LogDec((int)s.rx.frame_tail);
                { Process* cp = Scheduler::GetCurrentProcess();
                  SerialLogger::Log(" pid="); SerialLogger::LogDec(cp ? (int)cp->pid : -1);
                  SerialLogger::Log(" tn="); SerialLogger::Log(Scheduler::GetCurrentProcessName()); }
                SerialLogger::Log(" sys="); SerialLogger::LogDec((int)LinuxSyscall::CurrentSyscallNr());
                SerialLogger::Log(" ura="); SerialLogger::LogHex64(LinuxSyscall::CurrentSyscallUserRip());
                SerialLogger::Log("\r\n");
            }
        }
        // drained back below the mark: wake the writer parked on epollout.
        if (!peek && n > 0 && was_full && ring_room(s.rx, want) && s.peer_sd >= 0) wake = s.peer_sd;
        ret = n;
        peer_snap = s.peer_sd; shrd_snap = s.shutdown_rd ? 1 : 0;
        conn_snap = s.connected ? 1 : 0; type_snap = (int)s.type;
        // an empty ring is eof only once the peer is gone, otherwise eagain, because a
        // live read never answers 0. a shutdown_rd socket answers eof after draining.
        if (n == 0 && s.connected && s.peer_sd >= 0 && !s.shutdown_rd && !(len == 0 && avail_snap > 0)) ret = -11;
        break;
    }
    if (peek_fds) {
        const int nfds = cmsg->passed_fd_count;
        const bool ok = LinuxSyscall::ScmDup(cmsg);
        SpinLockGuard g(s.lk);   // the caller holds a reference on the socket: the frame is still there
        s.rx.frames[peek_fi].cmsg.passed_fd_count = nfds;
        s.rx.frames[peek_fi].busy = false;
        if (!ok) return -12;
    }
    rdd.flush();
    for (int k = 0; k < nd; k++) Close(drop[k]);
    if (wake >= 0 && g_data_ready_cb) g_data_ready_cb(wake);
    // diag: an eof/negative recv is the one answer a polled reader treats as a
    // dead peer. name the socket state so a wayland-proxy "read failed" can be
    // traced to the path that produced it.
    if (ret == 0 || ret < -11) {
        static int s_logs = 0;
        if (s_logs < 24) {
            s_logs++;
            SerialLogger::Log("[unixeof] sd="); SerialLogger::LogDec(sd);
            SerialLogger::Log(" ret="); SerialLogger::LogDec(ret);
            SerialLogger::Log(" len="); SerialLogger::LogDec(len);
            SerialLogger::Log(" ty="); SerialLogger::LogDec(type_snap);
            SerialLogger::Log(" peer="); SerialLogger::LogDec(peer_snap);
            SerialLogger::Log(" conn="); SerialLogger::LogDec(conn_snap);
            SerialLogger::Log(" shrd="); SerialLogger::LogDec(shrd_snap);
            SerialLogger::Log(" avail="); SerialLogger::LogDec((int)SK(sd).rx.avail());
            { Process* cp = Scheduler::GetCurrentProcess();
              SerialLogger::Log(" pid="); SerialLogger::LogDec(cp ? (int)cp->pid : -1); }
            SerialLogger::Log(" sys="); SerialLogger::LogDec((int)LinuxSyscall::CurrentSyscallNr());
            SerialLogger::Log(" ura="); SerialLogger::LogHex64(LinuxSyscall::CurrentSyscallUserRip());
            SerialLogger::Log(" "); SerialLogger::Log(SK(sd).path);
            SerialLogger::Log("\r\n");
        }
    }
    return ret;
}

int Shutdown(int sd, int how) {
    if (!in_range(sd)) return -1;
    Socket& s = SK(sd);
    {
        // diag: a shutdown(SHUT_RD) makes every later recv answer 0, which a
        // polled reader (wayland proxy among them) treats as a dead peer.
        static int s_sh = 0;
        if (s.in_use && s_sh < 24) {
            s_sh++;
            Process* cp = Scheduler::GetCurrentProcess();
            SerialLogger::Log("[unixshut] sd="); SerialLogger::LogDec(sd);
            SerialLogger::Log(" how="); SerialLogger::LogDec(how);
            SerialLogger::Log(" pid="); SerialLogger::LogDec(cp ? (int)cp->pid : -1);
            SerialLogger::Log(" "); SerialLogger::Log(s.path);
            SerialLogger::Log("\r\n");
        }
    }
    SpinLockGuard g(s.lk);
    if (!s.in_use) return -1;
    if (how == 0 || how == 2) s.shutdown_rd = true;
    if (how == 1 || how == 2) s.shutdown_wr = true;
    return 0;
}

int ShutdownStream(int sd, int how) {
    if (!in_range(sd)) return -1;
    Socket& s = SK(sd);
    int peer = -1;
    for (int attempt = 0; attempt < 16; attempt++) {
        int hint = __atomic_load_n(&s.peer_sd, __ATOMIC_ACQUIRE);
        PairLock pl; pl.lock(sd, hint);
        if (!s.in_use) { pl.unlock(); return -1; }
        if (s.peer_sd != hint) { pl.unlock(); continue; }
        if (how == 0 || how == 2) s.shutdown_rd = true;
        if (how == 1 || how == 2) {
            s.shutdown_wr = true;
            if (in_range(hint) && SK(hint).in_use) { SK(hint).shutdown_rd = true; peer = hint; }
        }
        pl.unlock();
        break;
    }
    if (g_data_ready_cb) {
        if (peer >= 0) g_data_ready_cb(peer);
        g_data_ready_cb(sd);
    }
    return 0;
}

// this is true when a stream socket's peer has closed, severing peer_sd and
// setting shutdown_wr. poll must report POLLHUP so a reader wakes and reaps it.
bool PeerClosed(int sd) {
    if (!in_range(sd)) return false;
    Socket& s = SK(sd);
    SpinLockGuard g(s.lk);
    return s.in_use && s.connected && s.peer_sd < 0 && !s.no_hup;
}

int Retain(int sd) {
    if (!in_range(sd)) return -1;
    __atomic_add_fetch(&SK(sd).refs, 1, __ATOMIC_ACQ_REL);   // dup runs without kls: atomic
    return 0;
}

int Close(int sd) {
    if (!in_range(sd)) return -1;
    Socket& s = SK(sd);
    // diag: who tears down a kernel-server connection (wayland/dbus/pulse)? a
    // close here (either end) is what the other side reads as eof. snapshot the
    // state under the pair lock, log it after the unlock (serial output holds
    // irq-off spinlocks far too long).
    SockTrace tr = {};
    bool is_ksrv = false, do_log = false;
    {
        int hint = __atomic_load_n(&s.peer_sd, __ATOMIC_ACQUIRE);
        PairLock pl; pl.lock(sd, hint);
        if (!s.in_use) { pl.unlock(); return -1; }
        tr.sd = sd; tr.gen = s.gen; tr.peer = s.peer_sd; tr.refs = s.refs;
        is_ksrv = s.is_kernel_server;
        if (in_range(hint)) {
            tr.pgen   = (int)SK(hint).gen;
            tr.pinuse = SK(hint).in_use ? 1 : 0;
        } else {
            tr.pgen = -1; tr.pinuse = -1;
        }
        for (int k = 0; k < UNIX_PATH_MAX; k++) tr.path[k] = s.path[k];
        // a close of either end of a connection to an in-kernel server is
        // exactly the event that killed a live firefox connection: always log
        // it (small cap), flag or not.
        do_log = is_ksrv || (in_range(hint) && SK(hint).in_use && SK(hint).is_kernel_server);
        pl.unlock();
    }
    if (is_ksrv && tr.path[0]) {
        static int s_cl = 0;
        if (s_cl < 64) { s_cl++; log_sock_event("ksrvclose", tr); }
    } else if (do_log) {
        // only a close that really SEVERS the link (last reference) is the event
        // the peer reads as eof. an earlier alias close just drops a pin and is
        // 60+ lines a boot of noise - keep those for the verbose flag alone.
        static int s_sev = 0;
        if (tr.refs <= 1 && s_sev < 64) { s_sev++; log_sock_event("usock-sev", tr); }
        else if (tr.refs > 1 && g_usocklog && g_usocklog_n < 4000) { g_usocklog_n++; log_sock_event("usock-refdrop", tr); }
    }
    if (g_usocklog && g_usocklog_n < 4000) { g_usocklog_n++; log_sock_event("usock-close", tr); }
    // a socketpair end inherited across fork is referenced by both the parent's
    // and the child's fd tables (same global sd). only the LAST close severs the
    // peer + frees the slot; an earlier close just drops this fd's reference, so
    // the still-live peer keeps working.
    {
        int r = __atomic_load_n(&s.refs, __ATOMIC_ACQUIRE);
        while (r > 1) {
            if (__atomic_compare_exchange_n(&s.refs, &r, r - 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                // diag: this close did not sever the link because another owner still holds the
                // socket. a client gets a broken pipe only when the last reference goes, so a
                // deferred sever explains the gap. not for a read or write reference while it runs.
                const uint64_t nr = LinuxSyscall::CurrentSyscallNr();
                const bool data = nr <= 1 || nr == 19 || nr == 20 || (nr >= 44 && nr <= 47);
                // 200 lines a minute; kurono.tracebudget=boot switches to a per-boot limit.
                static int s_perboot = -1;
                static uint32_t s_t0 = 0;
                if (s_perboot < 0) s_perboot = ls_boot_flag("kurono.tracebudget=boot") ? 1 : 0;
                if (!s_perboot && (uint32_t)(Timer::GetTicks() - s_t0) >= 60000u) { s_t0 = Timer::GetTicks(); g_usocklog_n = 0; }
                if (!data && (is_ksrv || do_log) && g_usocklog_n < (s_perboot ? 4000 : 200)) {
                    g_usocklog_n++;
                    SockTrace d = tr; d.refs = r;   // r is the pre-decrement count
                    log_sock_event("usock-defer", d);
                }
                return 0;
            }
        }
    }
    int woke = -1;
    int bl[UNIX_MAX_BACKLOG];
    int nbl = 0;
    uint8_t* rxdata = nullptr;
    Ring::Frame* rxfr = nullptr;
    uint32_t cl_tail = 0, cl_head = 0;
    {
        // the last reference: unlink and free under the table lock plus both socket locks. a
        // concurrent Close of the peer takes the same g_glock first, so the two never cross.
        SpinLockGuard gg(g_glock);
        for (int attempt = 0; attempt < 16; attempt++) {
            int hint = __atomic_load_n(&s.peer_sd, __ATOMIC_ACQUIRE);
            PairLock pl; pl.lock(sd, hint);
            if (!s.in_use) { pl.unlock(); return -1; }
            if (s.peer_sd != hint) { pl.unlock(); continue; }
            s.refs = 0;
            if (in_range(hint) && SK(hint).in_use) {
                Socket& ps = SK(hint);
                ps.shutdown_wr = true;     // peer's writes will start failing
                ps.peer_sd = -1;
                // Leave any buffered RX data on the peer so it can drain after
                // our close - connection-style EOF semantics.
                woke = hint;
            }
            s.peer_sd = -1;
            s.in_use = false;
            if (s.listening) {
                int bi = s.backlog_tail;
                while (bi != s.backlog_head && nbl < UNIX_MAX_BACKLOG) {
                    int bsd = s.backlog[bi];
                    if (in_range(bsd) && bsd != sd) bl[nbl++] = bsd;
                    bi = (bi + 1) % UNIX_MAX_BACKLOG;
                }
                s.backlog_head = s.backlog_tail = 0;
            }
            // give the slot's 64 kb ring and 51 kb frame ring back; the next
            // user of this sd allocates fresh ones (net memory returns to the
            // idle baseline when the last socket closes).
            cl_tail = s.rx.frame_tail; cl_head = s.rx.frame_head;   // the unread messages die with the socket: their dma-buf refs go back below, unlocked
            rxdata = s.rx.data;      s.rx.data = nullptr;    s.rx.cap = 0;
            rxfr   = s.rx.frames;    s.rx.frames = nullptr;
            pl.unlock();
            break;
        }
    }
    if (rxfr) {
        for (uint32_t i = cl_tail; i != cl_head; i++) {
            ControlMsg& fc = rxfr[i % Ring::FRAME_RING].cmsg;
            drop_files(fc, !is_ksrv);
            for (int k = 0; k < fc.passed_fd_count && k < UNIX_MAX_PASSED_FD; k++)
                if (fc.passed_dmabuf[k]) DriDev::DmabufUnref(fc.passed_dmabuf[k]);
        }
    }
    if (rxdata) KernelHeap::Free(rxdata);
    if (rxfr)   KernelHeap::Free(rxfr);
    // the peer is hung up (POLLHUP): wake its parked poller at once so a reader polling
    // a dead child's pipe sees eof immediately instead of waiting out its full 4 s poll timeout.
    if (woke >= 0 && g_data_ready_cb) g_data_ready_cb(woke);
    for (int k = 0; k < nbl; k++) Close(bl[k]);
    return 0;
}

int GetSockName(int sd, char* path, int path_len) {
    if (!in_range(sd) || !path || path_len <= 0) return -1;
    Socket& s = SK(sd);
    SpinLockGuard g(s.lk);
    if (!s.in_use) return -1;
    int i = 0;
    while (i < path_len - 1 && s.path[i]) { path[i] = s.path[i]; i++; }
    path[i] = 0;
    return i;
}

int GetPeerName(int sd, char* path, int path_len) {
    if (!in_range(sd) || !path) return -1;
    int peer = __atomic_load_n(&SK(sd).peer_sd, __ATOMIC_ACQUIRE);
    if (!in_range(peer)) return -1;
    return GetSockName(peer, path, path_len);
}

int GetPeerCred(int sd, Credentials* out) {
    if (!in_range(sd) || !out) return -1;
    SpinLockGuard g(SK(sd).lk);
    if (!SK(sd).in_use) return -1;
    *out = SK(sd).creds;
    return 0;
}

int GetPeerExe(int sd, char* out, int out_len) {
    if (!in_range(sd) || !out || out_len <= 0) return -1;
    SpinLockGuard g(SK(sd).lk);
    if (!SK(sd).in_use) return -1;
    int k = 0;
    while (k < out_len - 1 && SK(sd).creds_exe[k]) { out[k] = SK(sd).creds_exe[k]; k++; }
    out[k] = 0;
    return 0;
}

int GetMessageWriter(int sd, Credentials* out) {
    if (!in_range(sd) || !out) return -1;
    SpinLockGuard g(SK(sd).lk);
    if (!SK(sd).in_use || !SK(sd).msg_writer_valid) return -1;
    *out = SK(sd).msg_writer;
    return 0;
}

void RegisterServer(int sd, ConnectionCallback on_conn, DataCallback on_data,
                    void* user) {
    if (!in_range(sd)) return;
    SpinLockGuard gg(g_glock);
    Socket& s = SK(sd);
    SpinLockGuard g(s.lk);
    if (!s.in_use) return;
    s.on_connect = on_conn;
    s.on_data    = on_data;
    s.user       = user;
    s.is_kernel_server = true;
}

void SetServerLock(int sd, Spinlock* lock, NeedKlsCallback need_kls) {
    if (!in_range(sd)) return;
    SpinLockGuard gg(g_glock);
    Socket& s = SK(sd);
    SpinLockGuard g(s.lk);
    s.srv_lock = lock;
    s.srv_need_kls = need_kls;
}

// census: every live socket with unread bytes (the black-window hunt: is the
// last wayland event sitting unread in some ring?). diagnostic only, reads
// without the locks.
void DumpPending() {
    for (int i = 0; i < cap(); i++) {
        Socket& s = SK(i);
        if (!s.in_use) continue;
        SerialLogger::Log("[usock] sd="); SerialLogger::LogDec(i);
        SerialLogger::Log(" gen="); SerialLogger::LogDec((int)s.gen);
        SerialLogger::Log(" peer="); SerialLogger::LogDec(s.peer_sd);
        SerialLogger::Log(" unread="); SerialLogger::LogDec((int)s.rx.avail());
        SerialLogger::Log(s.is_kernel_server ? " ksrv" : "");
        SerialLogger::Log(s.listening ? " listen" : "");
        SerialLogger::Log(" pid="); SerialLogger::LogDec((int)s.creds.pid);
        SerialLogger::Log(" "); SerialLogger::Log(s.path);
        SerialLogger::Log("\r\n");
    }
}

int PendingBytes(int sd) {
    if (!in_range(sd)) return 0;
    Socket& s = SK(sd);
    SpinLockGuard g(s.lk);
    return s.in_use ? s.rx.avail() : 0;
}

// diag: copy the first n unread bytes of this socket's rx ring without consuming
// them (the first wayland message header names the ping-pong). returns how many
// were copied.
int PeekBytes(int sd, uint8_t* out, int n) {
    if (!in_range(sd) || !out || n <= 0) return 0;
    Socket& s = SK(sd);
    SpinLockGuard g(s.lk);
    if (!s.in_use) return 0;
    int avail = s.rx.avail();
    if (avail > n) avail = n;
    uint32_t off = s.rx.tail % s.rx.size();
    int first = (int)(s.rx.size() - off);
    if (first > avail) first = avail;
    block_copy(out, s.rx.data + off, first);
    if (avail > first) block_copy(out + first, s.rx.data, avail - first);
    return avail;
}

// a pipe whose writer finds it full gets a bigger ring: with 64 kb every 64 kb is a sleep and a
// wake on both ends (about 110 mb/s, a 1080p60 video picture stream needs 190). only pipes that
// fill up grow, the unread bytes stay. true when there is room now. kurono.pipegrow=0: no.
bool GrowPeerRing(int sd) {
    static int off = -1;
    if (off < 0) off = ls_boot_flag("kurono.pipegrow=0") ? 1 : 0;
    if (off || !in_range(sd)) return false;
    const int hint = __atomic_load_n(&SK(sd).peer_sd, __ATOMIC_ACQUIRE);
    if (!in_range(hint)) return false;
    Socket& ps = SK(hint);
    if (ps.rx.size() >= PIPE_GROWN_BYTES) return false;
    uint8_t* d = (uint8_t*)KernelHeap::Alloc(PIPE_GROWN_BYTES);
    if (!d) return false;
    uint8_t* old = d;
    bool grown = false;
    {
        SpinLockGuard g(ps.lk);
        if (ps.in_use && ps.rx.size() < PIPE_GROWN_BYTES && ps.rx.frame_head == ps.rx.frame_tail) {
            const uint32_t have = (uint32_t)ps.rx.avail(), at = ps.rx.tail % ps.rx.size();
            uint32_t first = ps.rx.size() - at;
            if (first > have) first = have;
            block_copy(d, ps.rx.data + at, (int)first);
            if (have > first) block_copy(d + first, ps.rx.data, (int)(have - first));
            old = ps.rx.data;
            ps.rx.data = d; ps.rx.cap = PIPE_GROWN_BYTES; ps.rx.tail = 0; ps.rx.head = have;
            grown = true;
        }
    }
    KernelHeap::Free(old);
    return grown;
}

// one pass over the readiness bits poll/epoll need (UN_READY_*), under the pair lock: the answer
// to "room to write" lives in the peer's ring.
uint32_t Readiness(int sd) {
    if (!in_range(sd)) return UN_READY_OUT;   // the write itself reports the error
    Socket& s = SK(sd);
    for (int attempt = 0; attempt < 16; attempt++) {
        int hint = __atomic_load_n(&s.peer_sd, __ATOMIC_ACQUIRE);
        PairLock pl; pl.lock(sd, hint);
        if (!s.in_use) { pl.unlock(); return UN_READY_OUT; }
        if (s.peer_sd != hint) { pl.unlock(); continue; }
        uint32_t r = 0;
        // readable when there are bytes OR (for a listen fd) a pending connection.
        if (s.rx.avail() > 0 || (s.listening && s.backlog_head != s.backlog_tail)) r |= UN_READY_IN;
        // a full peer ring makes the write eagain: out only with room.
        if (!s.connected || !in_range(hint) || !SK(hint).in_use) r |= UN_READY_OUT;
        else if (SK(hint).is_kernel_server || ring_room(SK(hint).rx, s.tx_want)) r |= UN_READY_OUT;
        if (s.connected && s.peer_sd < 0 && !s.no_hup) r |= UN_READY_HUP | UN_READY_RDHUP;
        if (s.shutdown_rd) r |= UN_READY_IN | UN_READY_RDHUP;   // eof is readable
        pl.unlock();
        return r;
    }
    return UN_READY_OUT;
}

bool Writable(int sd) { return (Readiness(sd) & UN_READY_OUT) != 0; }

uint32_t EventSeq(int sd) {
    if (!in_range(sd)) return 0;
    Socket& s = SK(sd);
    for (int attempt = 0; attempt < 16; attempt++) {
        int hint = __atomic_load_n(&s.peer_sd, __ATOMIC_ACQUIRE);
        PairLock pl; pl.lock(sd, hint);
        if (!s.in_use) { pl.unlock(); return 0; }
        if (s.peer_sd != hint) { pl.unlock(); continue; }
        uint32_t q = s.rx.head + (uint32_t)s.backlog_head * 0x9E3779B1u;   // data in, connections
        if (in_range(hint) && SK(hint).in_use) q += SK(hint).rx.tail;   // peer drained: writable
        else if (s.connected) q ^= 0x80000000u;                            // peer gone
        pl.unlock();
        return q;
    }
    return 0;
}

// bytes waiting in this socket's peer rx ring, which is what a write to `sd` delivers.
// Lets a poll probe tell an fd with no data because the signaler wrote the peer apart
// from an fd nobody wrote to. Returns -1 if the socket is unpaired.
int PeerPendingBytes(int sd) {
    if (!in_range(sd) || !SK(sd).in_use) return -1;
    int peer = SK(sd).peer_sd;
    if (!in_range(peer) || !SK(peer).in_use) return -1;
    return SK(peer).rx.avail();
}

// true when a listening socket has a connection waiting in its backlog. poll /
// epoll must report POLLIN on a listen fd so an accept loop (e.g. firefox's
// WaylandProxy, which listens on wayland-proxy-<pid> and forwards to wayland-0)
// wakes and accept()s the pending client. without it the proxy never accepts,
// so firefox's get_registry is never forwarded to the compositor.
bool HasPendingConnection(int sd) {
    if (!in_range(sd)) return false;
    Socket& s = SK(sd);
    SpinLockGuard g(s.lk);
    return s.in_use && s.listening && s.backlog_head != s.backlog_tail;
}

// kernel->client write core shared by KernelInject and KernelInjectMsg.
static int inject_core(int sd, const void* buf, int len, const ControlMsg* cm, bool all_or_nothing) {
    if (!in_range(sd)) return -1;
    Socket& s = SK(sd);
    for (int attempt = 0; attempt < 16; attempt++) {
        int hint = __atomic_load_n(&s.peer_sd, __ATOMIC_ACQUIRE);
        PairLock pl; pl.lock(sd, hint);
        if (!s.in_use) { pl.unlock(); return -1; }
        if (s.peer_sd != hint) { pl.unlock(); continue; }
        // a kernel server holds the accepted socket and reads client requests. replies must
        // go to the peer of that socket, which is the client's fd, not back into the
        // server's own receive ring.
        int target = sd;
        if (s.connected && in_range(hint) && SK(hint).in_use) target = hint;
        Socket& ts = SK(target);
        // KernelInjectAll is all-or-nothing; plain KernelInject keeps the
        // partial write wayland_server relies on.
        if (all_or_nothing && len > 0 && ts.rx.free() < len) { pl.unlock(); return 0; }
        int w = ring_write(ts.rx, (const uint8_t*)buf, len, cm, ts.type);
        pl.unlock();
        if (w > 0 && g_data_ready_cb) g_data_ready_cb(target);   // wake the client poller
        return w;
    }
    // the peer link changed under every attempt: the socket is still in use,
    // so this is not "gone" (a liveness probe or a flush must not drop the
    // client for it).
    return INJECT_RETRY;
}

int KernelInject(int sd, const void* buf, int len) { return inject_core(sd, buf, len, nullptr, false); }
int KernelInjectAll(int sd, const void* buf, int len) { return inject_core(sd, buf, len, nullptr, true); }

// kernel->client with ancillary data: same peer routing as KernelInject but
// the ControlMsg rides the ring frame, so the client's recvmsg installs the
// passed backing as a real memfd (SCM_RIGHTS out of an in-kernel server -
// the wl_keyboard.keymap fd is the first user).
int KernelInjectMsg(int sd, const void* buf, int len, const ControlMsg* cm) {
    return inject_core(sd, buf, len, cm, false);
}

int ActiveCount() {
    int n = 0;
    for (int i = 0; i < cap(); i++) if (SK(i).in_use) n++;
    return n;
}

void DumpProcNetUnix(char* buf, int max_len) {
    const char* hdr = "Num       RefCount Protocol Flags    Type St Inode Path\n";
    int p = 0;
    for (int i = 0; hdr[i] && p < max_len - 1; i++) buf[p++] = hdr[i];
    for (int i = 0; i < cap() && p < max_len - 80; i++) {
        if (!SK(i).in_use) continue;
        // ffffffff: 00000002 00000000 00010000 0001 03 12345 /path
        const char* s = "ffffffff: 00000002 00000000 ";
        for (int k = 0; s[k]; k++) buf[p++] = s[k];
        const char* fl = SK(i).listening ? "00010000 0001 01 " : "00000000 0001 03 ";
        for (int k = 0; fl[k]; k++) buf[p++] = fl[k];
        // skip inode
        buf[p++] = '0'; buf[p++] = ' ';
        for (int k = 0; SK(i).path[k] && p < max_len - 2; k++) buf[p++] = SK(i).path[k];
        buf[p++] = '\n';
    }
    buf[p] = 0;
}

}  // namespace UnixSocket
// end of file.
