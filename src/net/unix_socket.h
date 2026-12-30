#ifndef KURONO_NET_UNIX_SOCKET_H
#define KURONO_NET_UNIX_SOCKET_H

#include "../kernel/types.h"
#include "../proc/spinlock.h"

// AF_UNIX (a.k.a. AF_LOCAL) socket subsystem.
//
// Supports:
//   * SOCK_STREAM, SOCK_DGRAM, SOCK_SEQPACKET
//   * Pathname sockets (bind to /system/run/user/1000/wayland-0 etc.)
//   * Abstract namespace sockets (sun_path[0] == '\0'; len-prefixed name)
//   * socketpair() - pre-connected pair, used by every fork()ed process
//   * SCM_RIGHTS - file descriptor passing in cmsg control buffers
//   * SCM_CREDENTIALS - peer pid/uid/gid passing
//
// Usage from the syscall layer:
//   int sd = UnixSocket::Create(SOCK_STREAM);
//   UnixSocket::Bind(sd, "/system/run/user/1000/wayland-0");
//   UnixSocket::Listen(sd, 16);
//   int cd = UnixSocket::Accept(sd, peer_path, sizeof(peer_path));
//   UnixSocket::Send(cd, buf, len, 0, fds_to_pass, n_fds);
//   UnixSocket::Recv(cd, buf, len, 0, fds_received, &n_fds);
//
// A kernel-side "auto-handler" callback may be attached to a listening
// socket so the Wayland/PulseAudio/DBus servers can dispatch incoming
// bytes inside the kernel without a user-space process.

namespace UnixSocket {
    void DumpPending();   // census diagnostic

    enum SockType : uint8_t {
        UNIX_SOCK_STREAM    = 1,
        UNIX_SOCK_DGRAM     = 2,
        UNIX_SOCK_SEQPACKET = 5,
    };

    // the table starts at 64 slots and grows in chunks on demand up to this cap.
    static const int UNIX_MAX_SOCKETS   = 1024;
    // per-sd request buffers of the small in-kernel services (kss, kin, kui launch)
    // cover this many low slots; sds are handed out lowest-first.
    static const int UNIX_SVC_SLOTS     = 256;
    static const int UNIX_MAX_BACKLOG   = 16;
    static const int UNIX_RING_BYTES    = 65536;
    static const uint32_t PIPE_GROWN_BYTES = 1u << 20;
    bool GrowPeerRing(int sd);   // a full pipe's reader gets a 1 mb ring
    static const int UNIX_MAX_PASSED_FD = 32;
    static const int UNIX_PATH_MAX      = 108;

    // Send() returns this, with nothing queued, when the peer is an in-kernel server and the
    // calling cpu does not hold the linux layer's global lock (the handler needs it).
    static const int UNIX_NEED_KLS      = -4097;
    // bits of Readiness()
    static const uint32_t UN_READY_IN   = 1;
    static const uint32_t UN_READY_OUT  = 2;
    static const uint32_t UN_READY_HUP  = 4;
    static const uint32_t UN_READY_RDHUP = 8;   // no more bytes will arrive

    struct Credentials {
        uint32_t pid;       // the scheduler's
        uint32_t uid;
        uint32_t gid;
        uint32_t lpid;      // what getpid() gives in that program, 0 unknown; taken at connect, the thread that
                            // connected (gdbus uses a helper) may be gone a moment later
    };

    // Inline cmsg-style ancillary data attached to one send/recv call.
    struct ControlMsg {
        int      passed_fds[UNIX_MAX_PASSED_FD];
        // when a passed fd is a memfd/shm object, the sender resolves it to the
        // backing here so an in-kernel server (wayland wl_shm) can use the pages
        // directly - a raw client fd number is meaningless to the kernel.
        uint64_t passed_shm_base[UNIX_MAX_PASSED_FD];
        uint64_t passed_shm_size[UNIX_MAX_PASSED_FD];
        // the sender's memfd slot and the per-pass pin id: the receiver drops
        // exactly this pass, never "the slot by base".
        uint32_t passed_shm_slot[UNIX_MAX_PASSED_FD];
        uint32_t passed_shm_pin[UNIX_MAX_PASSED_FD];
        bool     passed_shm_ro[UNIX_MAX_PASSED_FD];   // the sender may only read it
        // when a passed fd is an AF_UNIX socket (firefox's e10s ipc channel sent to the fork server
        // via SCM_RIGHTS), the sender records its global socket sd here. The receiver then installs a
        // refcounted alias of the same socket, not a /dev/null stand-in.
        int      passed_sd[UNIX_MAX_PASSED_FD];
        bool     passed_is_socket[UNIX_MAX_PASSED_FD];
        // a passed dma-buf (kurono.kld.dri): its registry id, the in-flight reference rides with the message and is
        // adopted by the receiver or dropped with it. 0 = none. every producer builds a zeroed ControlMsg.
        uint32_t passed_dmabuf[UNIX_MAX_PASSED_FD];
        // any other open file: the linux layer's handle of a copy with references of its
        // own (LinuxSyscall::ScmTake). the receiver takes it over, whoever throws the
        // message away calls ScmDrop. for a socket it only carries type, flags and
        // name. 0 = none.
        uint32_t passed_file[UNIX_MAX_PASSED_FD];
        int      passed_fd_count;
        Credentials peer_creds;
        bool     creds_valid;
        Credentials writer_creds;   // task that sent this message (settings auth)
        bool     writer_valid;
    };

    typedef void (*ConnectionCallback)(int server_sd, int new_client_sd,
                                       void* user);
    typedef void (*DataCallback)(int sd, const uint8_t* data, int len,
                                 void* user);

    void Init();

    int  Create(SockType type);
    int  Bind(int sd, const char* path);          // pathname or abstract
    int  Listen(int sd, int backlog);
    int  Accept(int sd, char* peer_path, int peer_path_len);
    int  Connect(int sd, const char* path);
    int  Pair(SockType type, int* sd0, int* sd1);
    // named pipes: give a live end whose peer is gone a new one, keeping what is
    // buffered in it (returns the new end). NoHup: an end that never had a peer
    // reads end of file but reports no hangup.
    int  Repeer(int sd);
    void SetNoHup(int sd);

    // Read / write with optional ancillary data.
    int  Send(int sd, const void* buf, int len, int flags,
              const int* pass_fds = nullptr, int n_fds = 0);
    // Send with a fully-built ControlMsg (carries resolved shm backings for
    // memfd fds passed via SCM_RIGHTS). Used by the sendmsg syscall path.
    int  SendMsg(int sd, const void* buf, int len, int flags, const ControlMsg* cm);
    int  Recv(int sd, void* buf, int len, int flags,
              ControlMsg* cmsg = nullptr);
    // a receiver in the kernel that got a ControlMsg uses the pages or the socket in it:
    // the open files go back with this
    void DropFiles(ControlMsg& m);

    // An in-kernel server (wayland) calls this from inside its on_data handler
    // to retrieve the ancillary data (passed fds / shm backings) that arrived
    // with the message it is currently parsing. Returns true + fills *out, and
    // clears the pending slot.
    bool TakePendingControl(int sd, ControlMsg* out);
    // same, but opens a non-socket file handle move to the caller instead of dropping it
    bool TakePendingControlKeep(int sd, ControlMsg* out);
    int  Shutdown(int sd, int how);
    // shutdown as a tcp end sees it: shutting the write side gives the peer eof
    // after what is queued (loopback inet).
    int  ShutdownStream(int sd, int how);
    int  Close(int sd);
    // bump the open-fd refcount. the fork fd-table copy calls this for an
    // inherited socket so a later close of one fd does not tear down the peer
    // while another fd (the child's) still references the same socket.
    int  Retain(int sd);

    int  GetSockName(int sd, char* path, int path_len);
    int  GetPeerName(int sd, char* path, int path_len);
    int  GetPeerCred(int sd, Credentials* out);
    // executable path of the connecting task, capped at 127 bytes
    int  GetPeerExe(int sd, char* out, int out_len);
    // task that wrote the message currently being delivered to an on_data
    // handler, not the task that opened the connection.
    int  GetMessageWriter(int sd, Credentials* out);

    // In-kernel server hooks - Wayland/PulseAudio/DBus register here so
    // they can dispatch protocol traffic without a user-space process.
    void RegisterServer(int sd,
                        ConnectionCallback on_connect,
                        DataCallback       on_data,
                        void*              user);
    // a server with a lock of its own: it is taken around every hand-over of bytes to on_data,
    // which then runs without the linux layer's lock unless need_kls says these bytes (a request,
    // not sound) want it. order: linux layer -> this lock -> socket locks.
    typedef bool (*NeedKlsCallback)(int sd, const uint8_t* data, int len);
    void SetServerLock(int sd, Spinlock* lock, NeedKlsCallback need_kls);
    int  PendingBytes(int sd);
    int  PeekBytes(int sd, uint8_t* out, int n);   // diag: unread head without consuming
    int  PeerPendingBytes(int sd);       // bytes in the peer's rx ring
    bool HasPendingConnection(int sd);   // listen fd has a backlog conn -> POLLIN
    bool Writable(int sd);               // peer ring has room -> POLLOUT
    uint32_t EventSeq(int sd);           // activity counter for epollet edges
    bool PeerClosed(int sd);             // connected peer has closed -> POLLHUP
    uint32_t Readiness(int sd);          // UN_READY_* bits in one locked pass
    // the connected peer's sd (the in-kernel server side of a kernel client), -1 if none
    int  PeerSd(int sd);
    // diag: locked snapshot of the "peer hung up" fields at a drop site
    void SockState(int sd, int* peer, int* connected, int* shutdown_wr,
                   int* shutdown_rd, int* in_use);
    void SetVerboseLog(bool on);         // diag: kurono.usocklog=1 log every alloc/close
    int  Gen(int sd);                    // diag: live slot generation, 0 if not in use
    int  Refs(int sd);                   // diag: slot refcount, -1 if not in use
    bool IsStream(int sd);               // SOCK_STREAM (a pipe is one)
    bool NeedsKlsToSend(int sd);         // peer is an in-kernel server: a send must hold kls
    void SetKlsHeldHook(bool (*cb)());   // does this cpu hold kls?
    // registers a callback that runs with a socket sd as soon as data lands in its rx ring.
    // The linux layer uses it to wake a poll waiter parked on that socket at once, instead of
    // waiting for the ~8 ms timer.
    void SetDataReadyHook(void (*cb)(int sd));
    int  KernelInject(int sd, const void* buf, int len);  // kernel to client
int  KernelInjectAll(int sd, const void* buf, int len);  // all-or-nothing
    // KernelInject/KernelInjectMsg: bytes written (0 or short when the ring is
    // full), -1 when the socket is gone, INJECT_RETRY when the peer link kept
    // changing under every attempt (the socket is alive: try again later).
    static const int INJECT_RETRY = -11;
    // kernel to client, with ancillary data (SCM_RIGHTS from an in-kernel server, the
    // wl_keyboard.keymap fd path).
    int  KernelInjectMsg(int sd, const void* buf, int len, const ControlMsg* cm);

    // Resolve a socket path back to a listening sd, or -1.
    int  Lookup(const char* path);

    // Statistics for /proc/net/unix.
    int  ActiveCount();
    void DumpProcNetUnix(char* buf, int max_len);
}

#endif
