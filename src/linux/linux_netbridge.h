#pragma once
//  kurono os - linux network stack bridge
//  shares the network stack between kurono and linux subsystem.
//  linux programs see standard socket apis; the bridge translates
//  to kurono's native network stack.
//
//  provides:
//  - socket(), bind(), listen(), accept(), connect()
//  - send(), recv(), sendto(), recvfrom()
//  - /etc/resolv.conf integration
//  - ifconfig/ip addr output
//  - shared dns resolution

#include "../kernel/types.h"

#define LNET_MAX_SOCKETS   4096
// the bridge socket table grows on demand in chunks that are never moved or freed,
// so a LinuxSocket* and an fd index stay valid for the life of the system.
#define LNET_SOCK_CHUNK    32
#define LNET_MAX_BACKLOG    8
#define LNET_BUF_SIZE     4096

// address families
#define LAF_UNSPEC   0
#define LAF_UNIX     1     // unix domain socket
#define LAF_INET     2     // ipv4
#define LAF_INET6    10    // ipv6

// socket types
#define LSOCK_STREAM  1    // tcp
#define LSOCK_DGRAM   2    // udp
#define LSOCK_RAW     3    // raw

// protocol
#define LIPPROTO_TCP  6
#define LIPPROTO_UDP  17

// socket options
#define LSOL_SOCKET   1
#define LSO_REUSEADDR 2
#define LSO_KEEPALIVE 9
#define LSO_RCVTIMEO  20
#define LSO_SNDTIMEO  21
#define LSO_TYPE      3
#define LSO_ACCEPTCONN 30

// send/recv flags
#define LMSG_PEEK     0x02
#define LMSG_TRUNC    0x20
#define LMSG_DONTWAIT 0x40
#define LMSG_NOSIGNAL 0x4000

// shutdown how
#define LSHUT_RD     0
#define LSHUT_WR     1
#define LSHUT_RDWR   2

// fcntl commands / flags (mirror linux_syscall.h)
#define LF_GETFL      3
#define LF_SETFL      4
#define LFD_O_NONBLOCK 0x0800

// poll/epoll readiness bits returned by Readiness() - standard linux values,
// matching linux_syscall.cpp's L_EPOLL* so fd_readiness can or them in
// directly.
#define LNET_POLLIN   0x001
#define LNET_POLLOUT  0x004
#define LNET_POLLERR  0x008
#define LNET_POLLHUP  0x010
#define LNET_POLLRDHUP 0x2000

// sockaddr_in
struct LinuxSockaddrIn {
    uint16_t sin_family;
    uint16_t sin_port;       // network byte order
    uint32_t sin_addr;       // network byte order
    uint8_t  sin_zero[8];
} __attribute__((packed));

// sockaddr_un (unix domain)
struct LinuxSockaddrUn {
    uint16_t sun_family;
    char     sun_path[108];
} __attribute__((packed));

// generic sockaddr
struct LinuxSockaddr {
    uint16_t sa_family;
    char     sa_data[14];
} __attribute__((packed));

enum LinuxSocketState {
    LSOCK_CLOSED = 0,
    LSOCK_CREATED,
    LSOCK_BOUND,
    LSOCK_LISTENING,
    LSOCK_CONNECTED,
    LSOCK_CONNECTING
};

// a client that connected and is not accepted yet
struct LinuxPend {
    LinuxPend* next;
    int        sd;               // the server's end of the pair
    int        cli;              // client bridge slot
    uint32_t   cli_inst;
    uint32_t   cli_ip, dst_ip;
    uint16_t   cli_port;
};

struct LinuxDgram {
    LinuxDgram* next;
    uint32_t    ip;              // sender
    uint16_t    port;
    int         len;
    uint8_t     data[];
};

struct LinuxSocket {
    bool             mc_noloop;   // IP_MULTICAST_LOOP set to 0
    int              fd;
    int              family;
    int              type;
    int              protocol;
    LinuxSocketState state;
    bool             active;

    // local address
    uint32_t         local_addr;
    uint16_t         local_port;

    // remote address (for connected sockets)
    uint32_t         remote_addr;
    uint16_t         remote_port;

    // options
    bool             reuse_addr;
    bool             keepalive;
    bool             nonblocking;   // O_NONBLOCK via fcntl(F_SETFL)
    int              backlog;

    // buffers
    char             recv_buf[LNET_BUF_SIZE];
    int              recv_len;
    char             send_buf[LNET_BUF_SIZE];
    int              send_len;

    // underlying kurono socket (if mapped)
    int              kurono_socket;

    // owner
    int              owner_pid;

    // dup/fork refcount: Close() releases the kurono socket only when the
    // last linux fd referencing this slot closes.
    int              refs;
    // instance id: a slot reused by a new socket gets a new id, so a parked
    // connect record can prove the fd/backend still names the same socket.
    uint32_t         instance;
    uint8_t          conn_err_notified;   // WakeRxPollers wakes an error once
    uint8_t          tx_full;             // tx scoreboard seen full; WakeRxPollers wakes on the 0->free edge

    // loopback and server side, see linux_loopback.cpp
    uint8_t          lo;                  // lo_sd is one end of a 127.x connection
    int              lo_sd;
    uint8_t          lo_pending;          // connect waits for room in the listener's queue
    uint8_t          attaching;
    int              peer_idx;            // the other loopback end's slot, -1 unknown
    uint32_t         peer_inst;
    uint8_t          peer_reset;          // report ECONNRESET once
    uint8_t          inbound;             // accepted off the wire
    uint8_t          bound;               // holds local_port against other binds
    uint8_t          shut_rd, shut_wr;
    uint8_t          v6only;              // IPV6_V6ONLY
    int              so_error;
    uint32_t         ev_seq;              // epoll edges on listeners and udp queues
    int              q_count;
    int              net_waiting;         // wire clients last seen waiting
    LinuxPend*       q_head;
    LinuxPend*       q_tail;
    int              dg_count, dg_bytes;
    LinuxDgram*      dg_head;
    LinuxDgram*      dg_tail;
};

#define LNET_MAX_INTERFACES  4

struct LinuxNetInterface {
    char     name[16];       // e.g., "eth0", "lo"
    uint32_t ip_addr;        // ipv4
    uint32_t netmask;
    uint32_t gateway;
    uint32_t broadcast;
    uint8_t  mac[6];
    bool     up;
    bool     loopback;
    uint64_t rx_bytes;
    uint64_t tx_bytes;
    uint64_t rx_packets;
    uint64_t tx_packets;
    int      mtu;
};

//  linuxnetbridge - socket and network bridge

class LinuxNetBridge {
public:
    static void SetMcastLoop(int sd, bool on);   // IP_MULTICAST_LOOP
    static void Init();

    static int  Socket(int family, int type, int protocol, int owner_pid);
    // AF_INET6 sockets keep their addresses in the same 32 bit form (net/ipv6.h)
    static bool IsV6(int sockfd);
    static bool IsV6Only(int sockfd);
    static int  SetV6Only(int sockfd, bool on);
    static int  Bind(int sockfd, const LinuxSockaddrIn* addr);
    static int  Listen(int sockfd, int backlog);
    static int  Accept(int sockfd, LinuxSockaddrIn* peer, int owner_pid);   // new slot or -errno
    static int  UnixBacking(int sockfd);       // the unix sd under a loopback stream, -1 none
    static uint32_t EventSeq(int sockfd);
    static bool WaitsOnFull(int sockfd);       // a blocking send waits for room
    static bool IsServed(int sockfd);          // loopback, accepted or listening
    static bool IsDgram(int sockfd);
    static int  Option(int sockfd, int optname);
    static int  Connect(int sockfd, const LinuxSockaddrIn* addr);
    static int  Send(int sockfd, const void* buf, int len, int flags);
    static int  Recv(int sockfd, void* buf, int len, int flags);
    static int  Sendto(int sockfd, const void* buf, int len, int flags,
                        const LinuxSockaddrIn* dest_addr);
    static int  Recvfrom(int sockfd, void* buf, int len, int flags,
                          LinuxSockaddrIn* src_addr);
    static int  Shutdown(int sockfd, int how);
    static int  Close(int sockfd);
    static int  Setsockopt(int sockfd, int level, int optname,
                            const void* optval, int optlen);
    static int  Getsockopt(int sockfd, int level, int optname,
                            void* optval, int* optlen);
    // fcntl(F_GETFL/F_SETFL): tracks the O_NONBLOCK flag so a non-blocking
    // connect maps through to the kurono stack
    static int  Fcntl(int sockfd, int cmd, int arg);
    static bool IsNonblocking(int sockfd);
    static int  Getpeername(int sockfd, LinuxSockaddrIn* addr);
    static int  Getsockname(int sockfd, LinuxSockaddrIn* addr);

    // af_inet bridge over the kurono TCPStack (real backend, non-blocking
    // primitives only - the syscall layer owns all waiting).
    static int  ConnectPoll(int sockfd);
    // 0 if the slot is not an active bridge socket.
    static uint32_t SocketInstance(int sockfd);       // 0 / -EINPROGRESS / -ECONNREFUSED / -ETIMEDOUT
    static uint32_t Readiness(int sockfd);     // LNET_POLL* bitmask, lock-free reads
    static int  SockError(int sockfd);         // getsockopt(SO_ERROR) value, clears on read
    static void Retain(int sockfd);            // dup/fork refcount bump
    static bool DropRef(int sockfd);           // release a ref unless it is the last (kls does that one)
    static int  RxAvail(int sockfd);           // ioctl(FIONREAD)
    static void PumpTick();                    // rate-limited TCPStack::Tick (bsp only)
    // wakes the pollers parked on sockets that now have rx or hup, and settles the connect state.
    // Called right after the nic drain.
    static void WakeRxPollers();

    static void InitInterfaces();
    static LinuxNetInterface* GetInterface(const char* name);
    static LinuxNetInterface* GetInterfaces();
    static int  GetInterfaceCount();
    static void SetInterfaceIP(const char* name, uint32_t ip, uint32_t mask);
    static void SetInterfaceUp(const char* name, bool up);

    static int  Resolve(const char* hostname, uint32_t* ip_out);
    static void SetDNS(uint32_t primary, uint32_t secondary);
    static void GetDNS(uint32_t* primary, uint32_t* secondary);
    // pull address / mask / gateway / dns from the kernel eth0 and refresh
    // /etc/resolv.conf when the lease changed. called after dhcp ticks.
    static void RefreshFromKernel();

    static void Ifconfig(char* out, int max_out);
    static void IpAddr(char* out, int max_out);
    static void Netstat(char* out, int max_out);

    static uint16_t Htons(uint16_t v);
    static uint16_t Ntohs(uint16_t v);
    static uint32_t Htonl(uint32_t v);
    static uint32_t Ntohl(uint32_t v);
    static void     IpToStr(uint32_t ip, char* buf, int max);

    static void RegisterShellCommands(void* shell);

private:
    struct SockTable {   // chunked, grown by AllocSocket
        LinuxSocket* ch[LNET_MAX_SOCKETS / LNET_SOCK_CHUNK];
        int nch;
        int Count() const { return __atomic_load_n(&nch, __ATOMIC_ACQUIRE) * LNET_SOCK_CHUNK; }
        LinuxSocket& operator[](int i) { return ch[i / LNET_SOCK_CHUNK][i % LNET_SOCK_CHUNK]; }
    };
    static SockTable         sockets;
    static int               socket_count;
    static LinuxNetInterface interfaces[LNET_MAX_INTERFACES];
    static int               iface_count;
    static uint32_t          dns_primary;
    static uint32_t          dns_secondary;

    // find free socket
    static int AllocSocket();
    static LinuxSocket* GetSocket(int fd);

    // linux_loopback.cpp
    static bool IsLocalAddr(uint32_t ip);
    static bool PortBusy(int self, int type, uint32_t ip, uint16_t port, bool listeners_only);
    static uint16_t PickPort();
    static bool EnsurePort(LinuxSocket* s);
    static void InitSlot(int idx, int type, int owner_pid);
    static int  FindListener(uint32_t ip, uint16_t port);
    static void WakeConnectors(uint16_t port);
    static int  LoConnect(int sockfd, uint32_t ip, uint16_t port);
    static int  LoAttach(int sockfd);
    static int  LoSend(LinuxSocket* s, const void* buf, int len);
    static int  LoRecv(LinuxSocket* s, void* buf, int len, int flags);
    static uint32_t LoReadiness(LinuxSocket* s);
    static void DropPending(LinuxPend* n);
    static void DropLoEnd(int lo_sd, int peer_idx, uint32_t peer_inst);
    static void FreeDgrams(LinuxDgram* d);
    static void McastLoop(int sockfd, const void* buf, int len, uint16_t port);
    static int  UdpDeliver(int sockfd, const void* buf, int len, uint32_t ip, uint16_t port);
    static bool UdpPop(LinuxSocket* s, void* buf, int len, int flags, LinuxSockaddrIn* src, int* out);

    // shell handlers
    static int cmd_ifconfig(void* sh, int argc, const char** argv,
                             char* out, int mx);
    static int cmd_ip(void* sh, int argc, const char** argv,
                       char* out, int mx);
    static int cmd_netstat(void* sh, int argc, const char** argv,
                            char* out, int mx);
    static int cmd_nslookup(void* sh, int argc, const char** argv,
                             char* out, int mx);

    // helpers
    static int pa(char* out, int pos, int mx, const char* s);
    static int pd(char* out, int pos, int mx, int val);
};
