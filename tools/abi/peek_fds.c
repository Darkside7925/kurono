// MSG_PEEK on messages with fds, and datagrams against the room of the ring
#define T "peekfd"
#include "abi_test.h"
#include <sys/eventfd.h>
static int send_fds(int s, const int *fd, int n) {
    char c = 'f'; struct iovec v = { &c, 1 }; union { char b[CMSG_SPACE(32)]; struct cmsghdr h; } u; memset(&u, 0, sizeof u);
    struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = u.b, .msg_controllen = CMSG_SPACE(4 * n) };
    struct cmsghdr *h = CMSG_FIRSTHDR(&m); h->cmsg_level = SOL_SOCKET; h->cmsg_type = SCM_RIGHTS; h->cmsg_len = CMSG_LEN(4 * n); memcpy(CMSG_DATA(h), fd, 4 * n);
    return sendmsg(s, &m, 0) == 1 ? 0 : -1;
}
static int recv_fds(int s, int *fd, int flags) {
    char c; struct iovec v = { &c, 1 }; union { char b[CMSG_SPACE(32)]; struct cmsghdr h; } u;
    struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = u.b, .msg_controllen = sizeof u.b };
    if (recvmsg(s, &m, flags | MSG_DONTWAIT) != 1) return -1;
    struct cmsghdr *h = CMSG_FIRSTHDR(&m); if (!h) return 0;
    int n = (h->cmsg_len - CMSG_LEN(0)) / 4; memcpy(fd, CMSG_DATA(h), 4 * n); return n;
}
static int eof(int fd) { char c; struct pollfd p = { fd, POLLIN, 0 }; return poll(&p, 1, 300) == 1 && read(fd, &c, 1) == 0; }
struct rd { int s; int got[3]; };
static char big[1 << 20];
static void *reader(void *a) { struct rd *r = a; char *b = malloc(65536); for (int i = 0; i < 3; i++) { usleep(100000); r->got[i] = recv(r->s, b, 65536, 0); } free(b); return 0; }

int main(void) {
    alarm(20);
    for (int ty = 0; ty < 2; ty++) for (int round = 0; round < 60; round++) {
        int s[2], p[2], x[8], y[8], z[8]; char b[8] = "";
        socketpair(AF_UNIX, ty ? SOCK_DGRAM : SOCK_STREAM, 0, s); pipe(p);
        int u[2]; socketpair(AF_UNIX, SOCK_STREAM, 0, u);
        int mf = memfd_create("peek", 0); ftruncate(mf, 4096); pwrite(mf, "memfd", 5, 0);
        int fl = open("/tmp/peekfd.txt", O_CREAT | O_RDWR | O_TRUNC, 0600); if (write(fl, "file", 4) != 4) CHECK(0, "write");
        int ev = eventfd(5, EFD_NONBLOCK);
        int out[6] = { p[1], u[1], mf, fl, ev, p[0] };
        CHECK(send_fds(s[0], out, 6) == 0, "send");
        for (int i = 0; i < 6; i++) close(out[i]);
        CHECK(recv_fds(s[1], x, MSG_PEEK) == 6, "first peek");
        CHECK(recv_fds(s[1], y, MSG_PEEK) == 6, "second peek");
        for (int i = 0; i < 6; i++) close(x[i]);           // the message still holds them
        CHECK(recv_fds(s[1], z, 0) == 6, "receive");
        CHECK(recv_fds(s[1], x, 0) == -1 && errno == EAGAIN, "nothing left");
        for (int i = 0; i < 6; i++) close(y[i]);
        CHECK(write(z[0], "ab", 2) == 2 && read(z[5], b, 8) == 2 && b[1] == 'b', "pipe");
        CHECK(write(z[1], "cd", 2) == 2 && read(u[0], b, 8) == 2 && b[1] == 'd', "socket");
        CHECK(pread(z[2], b, 5, 0) == 5 && !memcmp(b, "memfd", 5), "memfd");
        CHECK(pread(z[3], b, 4, 0) == 4 && !memcmp(b, "file", 4), "file");
        unsigned long v = 0; CHECK(read(z[4], &v, 8) == 8 && v == 5, "eventfd %lu", v);
        close(z[0]); CHECK(eof(z[5]), "pipe: somebody still holds the writer");
        close(z[1]); CHECK(eof(u[0]), "socket: somebody still holds the end");
        for (int i = 2; i < 6; i++) close(z[i]);
        // a message with fds that nobody takes, looked at before
        pipe(p); send_fds(s[0], &p[1], 1); close(p[1]); recv_fds(s[1], x, MSG_PEEK); close(x[0]); close(s[0]); close(s[1]);
        CHECK(eof(p[0]), "unread message: the writer stayed open"); close(p[0]); close(u[0]);
        if (fails > 10) break;
    }
    unlink("/tmp/peekfd.txt");

    int s[2]; socketpair(AF_UNIX, SOCK_DGRAM, 0, s);
    memset(big, 'd', sizeof big);
    CHECK(send(s[0], big, sizeof big, MSG_DONTWAIT) == -1 && errno == EMSGSIZE, "send over the size");
    CHECK(write(s[0], big, sizeof big) == -1 && errno == EMSGSIZE, "write over the size");
    struct iovec v = { big, sizeof big }; struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1 };
    CHECK(sendmsg(s[0], &m, 0) == -1 && errno == EMSGSIZE, "sendmsg over the size");
    struct rd r = { s[1], { 0 } }; pthread_t th; pthread_create(&th, 0, reader, &r);
    for (int i = 0; i < 3; i++) CHECK(send(s[0], big, 40000 + i, 0) == 40000 + i, "a blocking send waits for its room");
    pthread_join(th, 0);
    CHECK(r.got[0] == 40000 && r.got[1] == 40001 && r.got[2] == 40002, "got %d %d %d", r.got[0], r.got[1], r.got[2]);
    int n = 0; while (n < 100 && send(s[0], big, 40000, MSG_DONTWAIT) == 40000) n++;
    CHECK(n > 0 && n < 100 && errno == EAGAIN, "full after %d", n);
    struct pollfd p = { s[0], POLLOUT, 0 };
    if (poll(&p, 1, 0) == 1) CHECK(send(s[0], big, 40000, MSG_DONTWAIT) == 40000, "poll says there is room, send does not");
    for (int i = 0; i < n; i++) recv(s[1], big, 40000, 0);
    CHECK(poll(&p, 1, 1000) == 1 && send(s[0], big, 40000, MSG_DONTWAIT) == 40000, "room again");
    size_t huge = 512u << 20; char *h = mmap(0, huge, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    v.iov_base = h; v.iov_len = huge; CHECK(recvmsg(s[1], &m, MSG_DONTWAIT) == 40000, "recvmsg with a large buffer");
    return done();
}
