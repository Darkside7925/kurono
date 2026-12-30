// hostile af_netlink and SIOCGIF checks (kurono.nltest=1)
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/epoll.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <net/if.h>
#include <netinet/in.h>

#ifndef AF_NETLINK
#define AF_NETLINK 16
#endif
#ifndef NETLINK_ROUTE
#define NETLINK_ROUTE 0
#endif
#ifndef MSG_TRUNC
#define MSG_TRUNC 0x20
#endif
#ifndef MSG_PEEK
#define MSG_PEEK 0x2
#endif
struct sockaddr_nl {
    unsigned short nl_family;
    unsigned short nl_pad;
    uint32_t nl_pid;
    uint32_t nl_groups;
};
struct nlmsghdr {
    uint32_t nlmsg_len;
    uint16_t nlmsg_type;
    uint16_t nlmsg_flags;
    uint32_t nlmsg_seq;
    uint32_t nlmsg_pid;
};
struct ifaddrmsg {
    uint8_t ifa_family;
    uint8_t ifa_prefixlen;
    uint8_t ifa_flags;
    uint8_t ifa_scope;
    uint32_t ifa_index;
};
struct rtattr {
    uint16_t rta_len;
    uint16_t rta_type;
};
#define NLMSG_ALIGNTO 4
#define NLMSG_ALIGN(len) (((len) + NLMSG_ALIGNTO - 1) & ~(NLMSG_ALIGNTO - 1))
#define NLMSG_HDRLEN ((int)NLMSG_ALIGN(sizeof(struct nlmsghdr)))
#define NLMSG_LENGTH(len) ((len) + NLMSG_HDRLEN)
#define NLMSG_DATA(nlh) ((void*)(((char*)(nlh)) + NLMSG_HDRLEN))
#define NLMSG_OK(nlh, len) ((len) >= (int)sizeof(struct nlmsghdr) && \
    (nlh)->nlmsg_len >= sizeof(struct nlmsghdr) && (nlh)->nlmsg_len <= (uint32_t)(len))
#define NLMSG_NEXT(nlh, len) ((len) -= NLMSG_ALIGN((nlh)->nlmsg_len), \
    (struct nlmsghdr*)(((char*)(nlh)) + NLMSG_ALIGN((nlh)->nlmsg_len)))
#define NLMSG_DONE 3
#define NLMSG_ERROR 2
#define NLM_F_REQUEST 0x01
#define NLM_F_ROOT 0x100
#define RTM_GETLINK 18
#define RTM_NEWADDR 20
#define RTM_GETADDR 22
#define IFA_ADDRESS 1
#define IFA_LOCAL 2
#define IFA_RTA(r) ((struct rtattr*)(((char*)(r)) + NLMSG_ALIGN(sizeof(struct ifaddrmsg))))
#define IFA_PAYLOAD(nlh) ((int)((nlh)->nlmsg_len) - NLMSG_LENGTH(sizeof(struct ifaddrmsg)))
#define RTA_ALIGNTO 4
#define RTA_ALIGN(len) (((len) + RTA_ALIGNTO - 1) & ~(RTA_ALIGNTO - 1))
#define RTA_OK(rta, len) ((len) >= (int)sizeof(struct rtattr) && \
    (rta)->rta_len >= sizeof(struct rtattr) && (rta)->rta_len <= (uint32_t)(len))
#define RTA_NEXT(rta, len) ((len) -= RTA_ALIGN((rta)->rta_len), \
    (struct rtattr*)(((char*)(rta)) + RTA_ALIGN((rta)->rta_len)))
#define RTA_DATA(rta) ((void*)(((char*)(rta)) + sizeof(struct rtattr)))
#define RTA_PAYLOAD(rta) ((int)((rta)->rta_len) - (int)sizeof(struct rtattr))

static int g_pass = 0, g_fail = 0;
static void chk(const char* name, int ok, const char* detail) {
    if (ok) g_pass++;
    else { g_fail++; fprintf(stderr, "[nltest] FAIL %s %s\n", name, detail ? detail : ""); }
}
static int nsock(void) {
    return socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
}
struct req {
    struct nlmsghdr h;
    struct ifaddrmsg m;
};
static int send_type(int fd, uint16_t type, uint32_t seq) {
    struct req r;
    memset(&r, 0, sizeof(r));
    r.h.nlmsg_len = sizeof(r);
    r.h.nlmsg_type = type;
    r.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_ROOT;
    r.h.nlmsg_seq = seq;
    r.h.nlmsg_pid = 0;
    r.m.ifa_family = AF_UNSPEC;
    return (int)send(fd, &r, sizeof(r), 0);
}
static int has_done(const uint8_t* buf, int n, int* addr_msgs) {
    int done = 0, am = 0;
    int left = n;
    const struct nlmsghdr* h = (const struct nlmsghdr*)buf;
    while (NLMSG_OK(h, left)) {
        if (h->nlmsg_type == NLMSG_DONE) done = 1;
        else if (h->nlmsg_type == NLMSG_ERROR) return 0;
        else if (h->nlmsg_type == RTM_NEWADDR && h->nlmsg_len >= NLMSG_LENGTH(sizeof(struct ifaddrmsg))) {
            am++;
            const struct ifaddrmsg* a = (const struct ifaddrmsg*)NLMSG_DATA(h);
            struct rtattr* rta = IFA_RTA(a);
            int rl = IFA_PAYLOAD(h);
            while (RTA_OK(rta, rl)) {
                if (rta->rta_type == IFA_LOCAL && RTA_PAYLOAD(rta) == 4 && a->ifa_family == AF_INET) {
                    const uint8_t* p = (const uint8_t*)RTA_DATA(rta);
                    if (p[0] == 127 && p[1] == 0 && p[2] == 0 && p[3] == 1) {
                        /* loopback present */
                    }
                }
                rta = RTA_NEXT(rta, rl);
            }
        }
        h = NLMSG_NEXT(h, left);
    }
    if (addr_msgs) *addr_msgs = am;
    return done;
}

int main(int argc, char** argv) {
    if (argc > 1 && !strcmp(argv[1], "--nofd")) {
        int fv = fcntl(3, F_GETFD);
        if (fv < 0) return 0;
        return fv == 1 ? 2 : 1;
    }
    uint8_t buf[8192];
    int fd = nsock();
    chk("socket", fd >= 0, "AF_NETLINK");
    if (fd < 0) { fprintf(stderr, "[nltest] DONE pass=%d fail=%d\n", g_pass, g_fail); return 1; }
    struct sockaddr_nl nl;
    memset(&nl, 0, sizeof(nl));
    nl.nl_family = AF_NETLINK;
    chk("bind-nl", bind(fd, (struct sockaddr*)&nl, sizeof(nl)) == 0, "affinity");
    struct sockaddr_in bad;
    memset(&bad, 0, sizeof(bad));
    bad.sin_family = AF_INET;
    chk("bind-bad", bind(fd, (struct sockaddr*)&bad, sizeof(bad)) < 0, "EAFNOSUPPORT");
    chk("send-getaddr", send_type(fd, RTM_GETADDR, 1) == (int)sizeof(struct req), "len");
    struct pollfd pf;
    pf.fd = fd; pf.events = POLLIN; pf.revents = 0;
    chk("poll-pending", poll(&pf, 1, 50) == 1 && (pf.revents & POLLIN), "readable");
    errno = 0;
    int sr = (int)recv(fd, buf, 20, 0);
    chk("recv-small", sr > 0 && sr <= 20, "truncated reply");
    chk("recv-next", send_type(fd, RTM_GETADDR, 7) == (int)sizeof(struct req), "send after short");
    int r = (int)recv(fd, buf, sizeof(buf), 0);
    int am = 0;
    chk("recv-getaddr", r > 0 && has_done(buf, r, &am), "NLMSG_DONE");
    chk("addr-lo", am >= 1, "loopback");
    int fds[31];
    memset(fds, -1, sizeof(fds));
    for (int i = 0; i < 31; i++) fds[i] = nsock();
    int all_open = 1; for (int i = 0; i < 31; i++) if (fds[i] < 0) all_open = 0;
    int extra = nsock();
    chk("slot-cap", all_open && extra < 0, "32 slots");
    if (extra >= 0) close(extra);
    for (int i = 0; i < 31; i++) if (fds[i] >= 0) close(fds[i]);
    chk("slot-reuse", nsock() >= 0, "after close");
    int fd2 = nsock();
    chk("slot-reuse2", fd2 >= 0, "second open");
    if (fd2 >= 0) close(fd2);

    // dup and fork share the pending reply; closing the original keeps it
    int d = dup(fd);
    chk("dup", d >= 0, "dup");
    if (d >= 0) {
        chk("send-dup", send_type(fd, RTM_GETLINK, 7) == (int)sizeof(struct req), "send");
        r = (int)recv(d, buf, sizeof(buf), 0);
        chk("recv-dup", r > 0 && has_done(buf, r, NULL), "reply");
        errno = 0;
        int r2 = (int)recv(fd, buf, sizeof(buf), 0);
        chk("recv-drained", r2 < 0 && (errno == EAGAIN || errno == EWOULDBLOCK), "EAGAIN");
        close(d);
    }
    chk("send-fork", send_type(fd, RTM_GETLINK, 8) == (int)sizeof(struct req), "send");
    pid_t pid = fork();
    if (pid == 0) {
        char cb[8192];
        int cr = (int)recv(fd, cb, sizeof(cb), 0);
        _exit(cr > 0 && has_done((uint8_t*)cb, cr, NULL) ? 0 : 2);
    }
    int st = 0;
    if (pid > 0) waitpid(pid, &st, 0);
    chk("fork-child-recv", pid > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0, "shared queue");
    errno = 0;
    chk("fork-parent-eagain", recv(fd, buf, sizeof(buf), 0) < 0 &&
        (errno == EAGAIN || errno == EWOULDBLOCK), "drained");

    // recvfrom/recvmsg fill sockaddr_nl and clamp addrlen
    chk("send-rf", send_type(fd, RTM_GETLINK, 9) == (int)sizeof(struct req), "send");
    struct sockaddr_nl sa; socklen_t sl = sizeof(sa);
    memset(&sa, 0, sizeof(sa));
    r = (int)recvfrom(fd, buf, sizeof(buf), 0, (struct sockaddr*)&sa, &sl);
    chk("recvfrom", r > 0 && sl == sizeof(sa) && sa.nl_family == AF_NETLINK, "sockaddr_nl");
    chk("send-rf-small", send_type(fd, RTM_GETLINK, 10) == (int)sizeof(struct req), "send");
    sl = 4;
    r = (int)recvfrom(fd, buf, sizeof(buf), 0, (struct sockaddr*)&sa, &sl);
    chk("recvfrom-clamp", r > 0 && sl == 12, "addrlen");
    struct iovec iov; iov.iov_base = buf; iov.iov_len = sizeof(buf);
    struct msghdr msg; memset(&msg, 0, sizeof(msg));
    struct sockaddr_nl msa; memset(&msa, 0, sizeof(msa));
    msg.msg_name = &msa; msg.msg_namelen = sizeof(msa);
    msg.msg_iov = &iov; msg.msg_iovlen = 1;
    chk("send-rm", send_type(fd, RTM_GETLINK, 11) == (int)sizeof(struct req), "send");
    r = (int)recvmsg(fd, &msg, 0);
    chk("recvmsg", r > 0 && msg.msg_namelen == sizeof(msa) && msa.nl_family == AF_NETLINK &&
        has_done(buf, r, NULL), "name+data");

    // bad user pointers give EFAULT, not a fault
    chk("bad-send-ptr", sendto(fd, (void*)0x1000, 64, 0, NULL, 0) < 0, "EFAULT");
    chk("bad-send-ptr2", sendto(fd, (void*)0x0000800000000000ull, 64, 0, NULL, 0) < 0, "EFAULT");
    chk("send-bad-recv", send_type(fd, RTM_GETLINK, 14) == (int)sizeof(struct req), "send");
    int br = (int)recvfrom(fd, (void*)0x1000, 64, 0, NULL, NULL);
    chk("bad-recv-ptr", br < 0, "EFAULT");
    chk("send-bad-recv2", send_type(fd, RTM_GETLINK, 15) == (int)sizeof(struct req), "send");
    chk("bad-recv-ptr2", recvfrom(fd, (void*)0x0000800000000000ull, 64, 0, NULL, NULL) < 0, "EFAULT");

    // random malformed requests and replies do not crash
    uint32_t seed = 0x12345678u;
    for (int i = 0; i < 1500; i++) {
        seed = seed * 1664525u + 1013904223u;
        int len = (int)(seed % 301u);
        for (int k = 0; k < len; k++) {
            seed = seed * 1664525u + 1013904223u;
            buf[k] = (uint8_t)(seed >> 24);
        }
        if (len >= 16 && (i & 3) == 0) {
            uint32_t l = (uint32_t)(seed % 400u);
            memcpy(buf, &l, 4);
            uint16_t ty = (uint16_t)((i & 1) ? RTM_GETLINK : RTM_GETADDR);
            memcpy(buf + 4, &ty, 2);
        }
        ssize_t s = send(fd, buf, (size_t)len, MSG_DONTWAIT);
        (void)s;
        (void)recv(fd, buf, 64, MSG_DONTWAIT);
        (void)recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
    }
    // unknown request type gets an ERROR message
    chk("send-unknown", send_type(fd, 99, 12) == (int)sizeof(struct req), "send");
    r = (int)recv(fd, buf, sizeof(buf), 0);
    chk("unknown-error", r >= (int)sizeof(struct nlmsghdr) + 4 &&
        ((struct nlmsghdr*)buf)->nlmsg_type == NLMSG_ERROR, "NLMSG_ERROR");

    // epoll readiness
    int ep = epoll_create1(EPOLL_CLOEXEC);
    chk("epoll-create", ep >= 0, "epoll");
    if (ep >= 0) {
        struct epoll_event ev; memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN; ev.data.fd = fd;
        chk("send-ep", send_type(fd, RTM_GETLINK, 13) == (int)sizeof(struct req), "send");
        chk("epoll-add", epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev) == 0, "add");
        struct epoll_event out;
        chk("epoll-ready", epoll_wait(ep, &out, 1, 100) == 1 && (out.events & EPOLLIN), "ready");
        r = (int)recv(fd, buf, sizeof(buf), 0);
        chk("epoll-drain", r > 0, "drained");
        pf.fd = fd; pf.events = POLLIN; pf.revents = 0;
        chk("poll-empty", poll(&pf, 1, 10) == 0, "timeout");
        close(ep);
    }

    // SIOCGIF* on an AF_UNIX socket (musl if_indextoname opens one)
    int us = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    chk("unix-sock", us >= 0, "AF_UNIX");
    if (us >= 0) {
        struct ifreq ifr; memset(&ifr, 0, sizeof(ifr));
        *(int*)((char*)&ifr + 16) = 1;
        chk("ifname-lo", ioctl(us, SIOCGIFNAME, &ifr) == 0 && strcmp(ifr.ifr_name, "lo") == 0, "lo");
        memset(&ifr, 0, sizeof(ifr));
        *(int*)((char*)&ifr + 16) = 2;
        chk("ifname-eth", ioctl(us, SIOCGIFNAME, &ifr) == 0 && strcmp(ifr.ifr_name, "eth0") == 0, "eth0");
        memset(&ifr, 0, sizeof(ifr));
        strcpy(ifr.ifr_name, "lo");
        chk("ifflags-lo", ioctl(us, SIOCGIFFLAGS, &ifr) == 0 && (ifr.ifr_flags & IFF_UP), "up");
        chk("index-lo", if_nametoindex("lo") == 1, "if_nametoindex");
        memset(&ifr, 0, sizeof(ifr));
        strcpy(ifr.ifr_name, "nope0");
        chk("ifname-bad", ioctl(us, SIOCGIFFLAGS, &ifr) < 0, "ENODEV");
        chk("ioctl-badptr", ioctl(us, SIOCGIFFLAGS, (void*)0x1000) < 0, "EFAULT");
        chk("ioctl-unknown", ioctl(us, 0x12345, &ifr) < 0 && errno == ENOTTY, "ENOTTY");
    }
    // short reads truncate and consume one reply; they never return EINVAL or
    // lose the queued request. recvmsg reports MSG_TRUNC.
    {
        uint8_t small[40];
        chk("short-send", send_type(fd, RTM_GETADDR, 20) == (int)sizeof(struct req), "send");
        r = (int)recv(fd, small, sizeof(small), 0);
        chk("short-recv-trunc", r > 0 && r <= (int)sizeof(small), "not EINVAL");
        chk("short-next-send", send_type(fd, RTM_GETADDR, 21) == (int)sizeof(struct req), "send");
        r = (int)recv(fd, buf, sizeof(buf), 0);
        chk("short-next-reply", r > (int)sizeof(struct nlmsghdr), "reply kept");
        struct iovec si; si.iov_base = small; si.iov_len = sizeof(small);
        struct msghdr sm; memset(&sm, 0, sizeof(sm));
        sm.msg_iov = &si; sm.msg_iovlen = 1;
        chk("short-msg-send", send_type(fd, RTM_GETLINK, 22) == (int)sizeof(struct req), "send");
        r = (int)recvmsg(fd, &sm, 0);
        chk("short-recvmsg-mtrunc", r > 0 && (sm.msg_flags & MSG_TRUNC), "MSG_TRUNC");
    }
    // MSG_PEEK (also with MSG_TRUNC, including a zero length) leaves the reply queued.
    {
        chk("peek-send", send_type(fd, RTM_GETADDR, 24) == (int)sizeof(struct req), "send");
        r = (int)recv(fd, buf, 0, MSG_PEEK | MSG_TRUNC);
        chk("peek-zero-trunc", r > 0, "length without consuming");
        r = (int)recv(fd, buf, 40, MSG_PEEK | MSG_TRUNC);
        chk("peek-small", r > 40, "full length");
        int nr = (int)recv(fd, buf, sizeof(buf), 0);
        int am2 = 0;
        chk("peek-still-queued", nr > 0 && has_done(buf, nr, &am2) && am2 >= 1, "message kept");
    }
    // 200 processes exit holding a netlink fd; the bounded slot table must be
    // fully returned and one more socket still works.
    {
        int bad = 0, zero = 0;
        for (int i = 0; i < 200; i++) {
            pid_t p = fork();
            if (p == 0) {
                int ns = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
                _exit(ns >= 0 ? 0 : 1);
            }
            if (p < 0) { bad++; continue; }
            int st = 0;
            if (waitpid(p, &st, 0) <= 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0) bad++;
            if (i == 199) zero = 1;
        }
        (void)zero;
        chk("exit200-children", bad == 0, "slot release on exit");
        int nfd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
        chk("exit200-reuse", nfd >= 0, "one more socket");
        if (nfd >= 0) {
            int sr = send_type(nfd, RTM_GETADDR, 23);
            int rr = (int)recv(nfd, buf, sizeof(buf), 0);
            chk("exit200-reply", sr == (int)sizeof(struct req) && rr > 0, "reply");
            close(nfd);
        }
    }
    // close-on-exec returns the netlink slot on execve, before the new image
    // runs
    {
        const char* self = "/home/user/nltestB";
        int cfd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
        chk("cloexec-open", cfd >= 0, "socket");
        if (cfd >= 0) fcntl(cfd, F_SETFD, FD_CLOEXEC);
        pid_t p = fork();
        if (p == 0) {
            if (cfd >= 0) { dup2(cfd, 3); fcntl(3, F_SETFD, FD_CLOEXEC); }
            execl(self, "nltest", "--nofd", (char*)0);
            fprintf(stderr, "[nltest] child execl errno=%d\n", errno);
            _exit(111);
        }
        int st = 0;
        bool ok = p > 0 && waitpid(p, &st, 0) == p && WIFEXITED(st) && WEXITSTATUS(st) == 0;
        if (!ok) fprintf(stderr, "[nltest] cloexec detail st=0x%x cfd=%d\n", st, cfd);
        chk("cloexec-netlink", ok, "fd closed on exec");
        if (cfd >= 0) close(cfd);
    }
    close(fd);
    fprintf(stderr, "[nltest] DONE pass=%d fail=%d\n", g_pass, g_fail);
    fprintf(stderr, "[nltest] %s\n", g_fail ? "FAIL" : "PASS");
    return g_fail ? 1 : 0;
}
