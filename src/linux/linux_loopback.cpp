// kurono os - af_inet loopback and servers for the linux network bridge a 127.x (or own address) tcp
// connection is a pair of AF_UNIX stream ends, so blocking, wakeups and eof come from the unix layer.
// This file keeps the port rules, each listener's queue of waiting clients and the udp datagram
// queues. TCPStack queues network clients, and Accept() picks them up.

#include "../net/ipv6_core.h"
#include "linux_netbridge.h"
#include "../kernel/heap.h"
#include "../net/tcpip.h"
#include "../net/unix_socket.h"
#include "../proc/kernel_locks.h"

extern void LinuxSyscallPollWakeInet(int backend_sd);

static const int LNB_DGRAM_MAX   = 65507;
static const int LNB_DQ_BYTES    = 262144;
static const int LNB_DQ_COUNT    = 128;
static const int LNB_SOMAXCONN   = 128;

static bool lnb_is_loop_net(uint32_t ip) { return (ip >> 24) == 127; }
static bool lnb_addr_overlap(uint32_t a, uint32_t b) { return !a || !b || a == b; }

bool LinuxNetBridge::IsLocalAddr(uint32_t ip) {
    return ip == 0 || lnb_is_loop_net(ip) || (TCPStack::GetIP() && ip == TCPStack::GetIP());
}

// g_net_lock held for everything down to Bind.
bool LinuxNetBridge::PortBusy(int self, int type, uint32_t ip, uint16_t port, bool listeners_only) {
    for (int i = 0; i < sockets.Count(); i++) {
        LinuxSocket* o = &sockets[i];
        if (i == self || !o->active || o->type != type || o->local_port != port) continue;
        if (!o->bound || !lnb_addr_overlap(o->local_addr, ip)) continue;
        // [::] with IPV6_V6ONLY and 0.0.0.0 share a port
        if ((o->v6only && sockets[self].family == LAF_INET) || (sockets[self].v6only && o->family == LAF_INET)) continue;
        if (listeners_only) {
            if (o->state == LSOCK_LISTENING) return true;
        } else if (!(sockets[self].reuse_addr && o->reuse_addr && o->state != LSOCK_LISTENING)) {
            return true;
        }
    }
    return false;
}

// a free port below the stack's own 49152+ range
uint16_t LinuxNetBridge::PickPort() {
    static uint16_t next = 32768;
    for (int tries = 0; tries < 16384; tries++) {
        if (next < 32768 || next >= 49152) next = 32768;
        uint16_t p = next++;
        bool used = false;
        for (int i = 0; i < sockets.Count() && !used; i++)
            used = sockets[i].active && sockets[i].local_port == p;
        if (!used) return p;
    }
    return 0;
}

bool LinuxNetBridge::EnsurePort(LinuxSocket* s) {
    if (s->local_port) return true;
    uint16_t p = PickPort();
    if (!p) return false;
    s->local_port = p;
    if (s->kurono_socket >= 0) TCPStack::Bind(s->kurono_socket, p);
    return true;
}

int LinuxNetBridge::Bind(int sockfd, const LinuxSockaddrIn* addr) {
    LinuxSocket* s = GetSocket(sockfd);
    if (!s || !addr) return -9;                         // -EBADF
    uint32_t ip = Ntohl(addr->sin_addr);
    uint16_t port = Ntohs(addr->sin_port);
    const bool group = s->type == LSOCK_DGRAM && (ip >> 28) >= 0xE;   // multicast, broadcast
    if (!IsLocalAddr(ip) && !group) return -99;         // -EADDRNOTAVAIL

    SpinLockCpuGuard g(g_net_lock);
    if (s->local_port) return -22;                      // already bound
    if (port) {
        if (PortBusy(sockfd, s->type, ip, port, false)) return -98;   // -EADDRINUSE
    } else {
        port = PickPort();
        if (!port) return -98;
    }
    s->local_addr = ip;
    s->local_port = port;
    s->bound = 1;
    if (s->kurono_socket >= 0) TCPStack::Bind(s->kurono_socket, port);
    if (s->state == LSOCK_CREATED) s->state = LSOCK_BOUND;
    return 0;
}

int LinuxNetBridge::Listen(int sockfd, int backlog) {
    LinuxSocket* s = GetSocket(sockfd);
    if (!s) return -9;
    if (s->type != LSOCK_STREAM) return -95;            // -EOPNOTSUPP
    if (backlog < 0 || backlog > LNB_SOMAXCONN) backlog = LNB_SOMAXCONN;

    SpinLockCpuGuard g(g_net_lock);
    if (s->state == LSOCK_CONNECTED || s->state == LSOCK_CONNECTING) return -22;
    if (!EnsurePort(s)) return -98;
    if (s->state != LSOCK_LISTENING && PortBusy(sockfd, s->type, s->local_addr, s->local_port, true))
        return -98;
    s->bound = 1;
    s->backlog = backlog;
    s->state = LSOCK_LISTENING;
    // a 127.x listener is never offered to the wire
    if (!lnb_is_loop_net(s->local_addr) && s->kurono_socket >= 0)
        TCPStack::Listen(s->kurono_socket, backlog);
    return 0;
}

int LinuxNetBridge::FindListener(uint32_t ip, uint16_t port) {
    int any = -1;
    for (int i = 0; i < sockets.Count(); i++) {
        LinuxSocket* o = &sockets[i];
        if (!o->active || o->type != LSOCK_STREAM || o->state != LSOCK_LISTENING) continue;
        if (o->local_port != port) continue;
        if (ip == IPv6Core::LOOP6 ? o->family != LAF_INET6 : o->v6only) continue;
        if (o->local_addr == ip) return i;
        if (!o->local_addr) any = i;
    }
    return any;
}

void LinuxNetBridge::WakeConnectors(uint16_t port) {
    for (int i = 0; i < sockets.Count(); i++)
        if (sockets[i].active && sockets[i].lo_pending && sockets[i].remote_port == port)
            LinuxSyscallPollWakeInet(i);
}

// hand the listener one end of a fresh pair. 0, -EINPROGRESS while its queue is
// full, or an error.
int LinuxNetBridge::LoAttach(int sockfd) {
    LinuxSocket* s = GetSocket(sockfd);
    if (!s) return -9;
    if (__atomic_exchange_n(&s->attaching, (uint8_t)1, __ATOMIC_ACQ_REL)) return -115;
    struct Unbusy { uint8_t* f; ~Unbusy() { __atomic_store_n(f, (uint8_t)0, __ATOMIC_RELEASE); } } unbusy{&s->attaching};
    if (s->lo) return 0;
    {
        SpinLockCpuGuard g(g_net_lock);
        int l = FindListener(s->remote_addr, s->remote_port);
        if (l < 0) return -111;
        if (sockets[l].q_count > sockets[l].backlog) {
            s->state = LSOCK_CONNECTING;
            s->lo_pending = 1;
            return -115;
        }
    }
    int a = -1, b = -1;
    if (UnixSocket::Pair(UnixSocket::UNIX_SOCK_STREAM, &a, &b) != 0) return -105;   // -ENOBUFS
    LinuxPend* n = (LinuxPend*)KernelHeap::Alloc(sizeof(LinuxPend));
    int l = -1, r = n ? 0 : -105;
    if (n) {
        SpinLockCpuGuard g(g_net_lock);
        l = FindListener(s->remote_addr, s->remote_port);
        if (l < 0) r = -111;
        else {
            LinuxSocket* ls = &sockets[l];
            n->next = nullptr;
            n->sd = b;
            n->cli = sockfd;
            n->cli_inst = s->instance;
            n->cli_ip = s->local_addr ? s->local_addr : s->remote_addr;
            n->cli_port = s->local_port;
            n->dst_ip = s->remote_addr;
            s->lo_sd = a;
            s->peer_idx = -1;
            if (!s->local_addr) s->local_addr = n->cli_ip;
            s->state = LSOCK_CONNECTED;
            s->lo_pending = 0;
            __atomic_store_n(&s->lo, (uint8_t)1, __ATOMIC_RELEASE);
            if (ls->q_tail) ls->q_tail->next = n; else ls->q_head = n;
            ls->q_tail = n;
            __atomic_add_fetch(&ls->q_count, 1, __ATOMIC_ACQ_REL);
            __atomic_add_fetch(&ls->ev_seq, 1u, __ATOMIC_RELAXED);
        }
    }
    if (r) {
        UnixSocket::Close(a);
        UnixSocket::Close(b);
        if (n) KernelHeap::Free(n);
        return r;
    }
    LinuxSyscallPollWakeInet(l);
    LinuxSyscallPollWakeInet(sockfd);
    return 0;
}

int LinuxNetBridge::LoConnect(int sockfd, uint32_t ip, uint16_t port) {
    LinuxSocket* s = GetSocket(sockfd);
    if (!s) return -9;
    {
        SpinLockCpuGuard g(g_net_lock);
        if (s->state == LSOCK_LISTENING) return -106;   // -EISCONN
        if (!EnsurePort(s)) return -99;
        s->remote_addr = ip ? ip : 0x7F000001u;
        s->remote_port = port;
        s->so_error = 0;
    }
    return LoAttach(sockfd);
}

// g_net_lock held: turn a slot the caller just claimed into a live socket
void LinuxNetBridge::InitSlot(int idx, int type, int owner_pid) {
    static uint32_t s_inst = 0;
    LinuxSocket* s = &sockets[idx];
    memset(s, 0, sizeof(LinuxSocket));
    // a fresh socket in this slot is a different instance.
    s->instance = __atomic_add_fetch(&s_inst, 1u, __ATOMIC_RELAXED);
    if (!s->instance) s->instance = __atomic_add_fetch(&s_inst, 1u, __ATOMIC_RELAXED);
    s->fd = idx;
    s->family = LAF_INET;
    s->type = type;
    s->state = LSOCK_CREATED;
    s->owner_pid = owner_pid;
    s->kurono_socket = -1;
    s->peer_idx = -1;
    s->nonblocking = true;
    s->refs = 1;
    s->active = true;
    socket_count++;
}

int LinuxNetBridge::Accept(int sockfd, LinuxSockaddrIn* peer, int owner_pid) {
    LinuxSocket* s = GetSocket(sockfd);
    if (!s) return -9;
    LinuxPend* n = nullptr;
    int idx;
    uint32_t pip = 0;
    uint16_t pport = 0;
    {
        SpinLockCpuGuard g(g_net_lock);
        if (s->type != LSOCK_STREAM) return -95;
        if (s->state != LSOCK_LISTENING) return -22;
        if (!s->q_head && TCPStack::PendingAccept(s->kurono_socket) <= 0) return -11;
        idx = AllocSocket();
        if (idx < 0) return -24;
        if ((n = s->q_head) != nullptr) {
            s->q_head = n->next;
            if (!s->q_head) s->q_tail = nullptr;
            __atomic_sub_fetch(&s->q_count, 1, __ATOMIC_ACQ_REL);
            InitSlot(idx, LSOCK_STREAM, owner_pid);
            LinuxSocket* c = &sockets[idx];
            c->family = s->family;
            c->lo = 1;
            c->lo_sd = n->sd;
            c->local_addr = n->dst_ip;
            pip = n->cli_ip;
            pport = n->cli_port;
            LinuxSocket* cli = GetSocket(n->cli);
            if (cli && cli->instance == n->cli_inst) {
                c->peer_idx = n->cli;
                c->peer_inst = n->cli_inst;
                cli->peer_idx = idx;
                cli->peer_inst = c->instance;
            }
        } else {
            int child = TCPStack::Accept(s->kurono_socket);
            if (child < 0) return -11;
            InitSlot(idx, LSOCK_STREAM, owner_pid);
            LinuxSocket* c = &sockets[idx];
            c->kurono_socket = child;
            c->family = s->family;
            c->inbound = 1;
            c->local_addr = TCPStack::GetIP();   // an ipv6 peer: reported from the remote
            TCPStack::GetAddrInfo(child, nullptr, nullptr, &pip, &pport);
        }
        LinuxSocket* c = &sockets[idx];
        c->local_port = s->local_port;
        c->remote_addr = pip;
        c->remote_port = pport;
        c->reuse_addr = s->reuse_addr;
        c->state = LSOCK_CONNECTED;
    }
    if (n) {
        KernelHeap::Free(n);
        WakeConnectors(s->local_port);   // room in the queue again
    }
    if (peer) {
        memset(peer, 0, sizeof(*peer));
        peer->sin_family = LAF_INET;
        peer->sin_addr = Htonl(pip);
        peer->sin_port = Htons(pport);
    }
    return idx;
}

// reset whoever still waits in a closing listener's queue
void LinuxNetBridge::DropPending(LinuxPend* n) {
    while (n) {
        LinuxPend* next = n->next;
        {
            SpinLockCpuGuard g(g_net_lock);
            LinuxSocket* cli = GetSocket(n->cli);
            if (cli && cli->instance == n->cli_inst) cli->peer_reset = 1;
        }
        UnixSocket::Close(n->sd);
        LinuxSyscallPollWakeInet(n->cli);
        KernelHeap::Free(n);
        n = next;
    }
}

// the last fd on a loopback end is gone. unread bytes make it a reset.
void LinuxNetBridge::DropLoEnd(int lo_sd, int peer_idx, uint32_t peer_inst) {
    if (UnixSocket::PendingBytes(lo_sd) > 0) {
        SpinLockCpuGuard g(g_net_lock);
        LinuxSocket* p = GetSocket(peer_idx);
        if (p && p->instance == peer_inst) p->peer_reset = 1;
    }
    UnixSocket::Close(lo_sd);
}

void LinuxNetBridge::FreeDgrams(LinuxDgram* d) {
    while (d) {
        LinuxDgram* next = d->next;
        KernelHeap::Free(d);
        d = next;
    }
}

int LinuxNetBridge::UdpDeliver(int sockfd, const void* buf, int len, uint32_t ip, uint16_t port) {
    LinuxSocket* s = GetSocket(sockfd);
    if (!s) return -9;
    if (len > LNB_DGRAM_MAX) return -90;                // -EMSGSIZE
    if (!ip) ip = 0x7F000001u;
    LinuxDgram* d = (LinuxDgram*)KernelHeap::Alloc(sizeof(LinuxDgram) + (size_t)len);
    if (!d) return -105;
    d->next = nullptr;
    d->len = len;
    memcpy(d->data, buf, (size_t)len);
    int wake = -1;
    {
        SpinLockCpuGuard g(g_net_lock);
        if (!EnsurePort(s)) { wake = -2; }
        else {
            d->ip = s->local_addr ? s->local_addr : ip == IPv6Core::LOOP6 ? ip : lnb_is_loop_net(ip) ? 0x7F000001u : ip;
            d->port = s->local_port;
            int to = -1;
            for (int i = 0; i < sockets.Count(); i++) {
                LinuxSocket* o = &sockets[i];
                if (!o->active || o->type != LSOCK_DGRAM || o->local_port != port) continue;
                if (o->local_addr && o->local_addr != ip) continue;
                if (ip == IPv6Core::LOOP6 ? o->family != LAF_INET6 : o->v6only) continue;
                if (o->state == LSOCK_CONNECTED) {
                    // a connected socket only hears its peer
                    if (o->remote_addr != d->ip || o->remote_port != d->port) continue;
                    to = i;
                    break;
                }
                if (to < 0) to = i;
            }
            if (to >= 0) {
                LinuxSocket* o = &sockets[to];
                if (o->dg_count < LNB_DQ_COUNT && o->dg_bytes + len <= LNB_DQ_BYTES) {
                    if (o->dg_tail) o->dg_tail->next = d; else o->dg_head = d;
                    o->dg_tail = d;
                    o->dg_bytes += len;
                    __atomic_add_fetch(&o->dg_count, 1, __ATOMIC_ACQ_REL);
                    __atomic_add_fetch(&o->ev_seq, 1u, __ATOMIC_RELAXED);
                    d = nullptr;
                    wake = to;
                }
            } else if (s->state == LSOCK_CONNECTED && s->remote_port == port) {
                s->so_error = 111;      // nobody there: the next call hears it
                wake = sockfd;
            }
        }
    }
    if (d) KernelHeap::Free(d);
    if (wake == -2) return -98;
    if (wake >= 0) LinuxSyscallPollWakeInet(wake);
    return len;
}

bool g_udp_mcloop = true;   // kurono.mcloop=0: multicast only goes to the wire

// a datagram sent to a multicast group also reaches the local sockets on that
// port, the sender included, as IP_MULTICAST_LOOP (on by default) does on linux.
// firefox resolves the ".local" addresses of a webrtc call this way: the call
// between two tabs of one machine failed without it.
void LinuxNetBridge::McastLoop(int sockfd, const void* buf, int len, uint16_t port) {
    LinuxSocket* s = GetSocket(sockfd);
    if (!g_udp_mcloop || !s || s->mc_noloop || len > LNB_DGRAM_MAX) return;
    uint32_t from = TCPStack::GetIP();
    for (int i = 0; ; i++) {
        LinuxDgram* d = (LinuxDgram*)KernelHeap::Alloc(sizeof(LinuxDgram) + (size_t)len);
        if (!d) return;
        d->next = nullptr;
        d->len = len;
        memcpy(d->data, buf, (size_t)len);
        int wake = -1;
        bool more = false;
        {
            SpinLockCpuGuard g(g_net_lock);
            if (EnsurePort(s)) {
                for (; i < sockets.Count(); i++) {
                    LinuxSocket* o = &sockets[i];
                    if (!o->active || o->type != LSOCK_DGRAM || o->local_port != port || o->family != LAF_INET) continue;
                    if (o->state == LSOCK_CONNECTED) continue;
                    more = true;
                    if (o->dg_count >= LNB_DQ_COUNT || o->dg_bytes + len > LNB_DQ_BYTES) break;
                    d->ip = from ? from : 0x7F000001u;
                    d->port = s->local_port;
                    if (o->dg_tail) o->dg_tail->next = d; else o->dg_head = d;
                    o->dg_tail = d;
                    o->dg_bytes += len;
                    __atomic_add_fetch(&o->dg_count, 1, __ATOMIC_ACQ_REL);
                    __atomic_add_fetch(&o->ev_seq, 1u, __ATOMIC_RELAXED);
                    d = nullptr;
                    wake = i;
                    break;
                }
            }
        }
        if (d) KernelHeap::Free(d);
        if (wake >= 0) LinuxSyscallPollWakeInet(wake);
        if (!more) return;
    }
}

void LinuxNetBridge::SetMcastLoop(int sd, bool on) {
    LinuxSocket* s = GetSocket(sd);
    if (s) s->mc_noloop = !on;
}

// false when the queue is empty
bool LinuxNetBridge::UdpPop(LinuxSocket* s, void* buf, int len, int flags,
                            LinuxSockaddrIn* src, int* out) {
    LinuxDgram* d;
    {
        SpinLockCpuGuard g(g_net_lock);
        d = s->dg_head;
        if (!d) return false;
        int n = d->len < len ? d->len : len;
        if (n > 0) memcpy(buf, d->data, (size_t)n);
        *out = (flags & LMSG_TRUNC) ? d->len : n;
        if (src) {
            memset(src, 0, sizeof(*src));
            src->sin_family = LAF_INET;
            src->sin_addr = Htonl(d->ip);
            src->sin_port = Htons(d->port);
        }
        if (flags & LMSG_PEEK) return true;
        s->dg_head = d->next;
        if (!s->dg_head) s->dg_tail = nullptr;
        s->dg_bytes -= d->len;
        __atomic_sub_fetch(&s->dg_count, 1, __ATOMIC_ACQ_REL);
    }
    KernelHeap::Free(d);
    return true;
}

int LinuxNetBridge::LoSend(LinuxSocket* s, const void* buf, int len) {
    if (s->peer_reset) { s->peer_reset = 0; return -104; }   // -ECONNRESET
    if (s->shut_wr) return -32;
    return UnixSocket::Send(s->lo_sd, buf, len, 0);
}

int LinuxNetBridge::LoRecv(LinuxSocket* s, void* buf, int len, int flags) {
    if (s->peer_reset) { s->peer_reset = 0; return -104; }
    if (flags & LMSG_PEEK) {
        int n = UnixSocket::PeekBytes(s->lo_sd, (uint8_t*)buf, len);
        if (n > 0) return n;
        return (UnixSocket::Readiness(s->lo_sd) & UnixSocket::UN_READY_RDHUP) ? 0 : -11;
    }
    return UnixSocket::Recv(s->lo_sd, buf, len, 0);
}

uint32_t LinuxNetBridge::LoReadiness(LinuxSocket* s) {
    uint32_t u = UnixSocket::Readiness(s->lo_sd), r = 0;
    if (u & UnixSocket::UN_READY_IN)    r |= LNET_POLLIN;
    if (u & UnixSocket::UN_READY_OUT)   r |= LNET_POLLOUT;
    if (u & UnixSocket::UN_READY_RDHUP) r |= LNET_POLLRDHUP | LNET_POLLIN;
    if (u & UnixSocket::UN_READY_HUP)   r |= LNET_POLLOUT;   // the write reports it
    if (s->shut_wr && (u & (UnixSocket::UN_READY_HUP | UnixSocket::UN_READY_RDHUP))) r |= LNET_POLLHUP;
    if (s->peer_reset) r |= LNET_POLLIN | LNET_POLLOUT | LNET_POLLERR | LNET_POLLHUP;
    return r;
}

int LinuxNetBridge::UnixBacking(int sockfd) {
    LinuxSocket* s = GetSocket(sockfd);
    return s && __atomic_load_n(&s->lo, __ATOMIC_ACQUIRE) ? s->lo_sd : -1;
}

uint32_t LinuxNetBridge::EventSeq(int sockfd) {
    LinuxSocket* s = GetSocket(sockfd);
    if (!s) return 0;
    if (__atomic_load_n(&s->lo, __ATOMIC_ACQUIRE)) return UnixSocket::EventSeq(s->lo_sd);
    return __atomic_load_n(&s->ev_seq, __ATOMIC_RELAXED);
}

// a blocking send on a stream waits for room until everything is queued
bool LinuxNetBridge::WaitsOnFull(int sockfd) {
    LinuxSocket* s = GetSocket(sockfd);
    return s && s->type == LSOCK_STREAM;
}

bool LinuxNetBridge::IsServed(int sockfd) {
    LinuxSocket* s = GetSocket(sockfd);
    return s && (s->lo || s->inbound || s->state == LSOCK_LISTENING);
}

bool LinuxNetBridge::IsDgram(int sockfd) {
    LinuxSocket* s = GetSocket(sockfd);
    return s && s->type == LSOCK_DGRAM;
}

int LinuxNetBridge::Option(int sockfd, int optname) {
    LinuxSocket* s = GetSocket(sockfd);
    if (!s) return 0;
    switch (optname) {
        case LSO_REUSEADDR:  return s->reuse_addr ? 1 : 0;
        case LSO_TYPE:       return s->type;
        case LSO_ACCEPTCONN: return s->state == LSOCK_LISTENING ? 1 : 0;
        default:             return 0;
    }
}
// end of file.
