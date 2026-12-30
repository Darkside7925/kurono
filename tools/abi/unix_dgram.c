#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>

#define SZ 20000
static unsigned char sbuf[SZ], rbuf[SZ];

int main(void) {
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) != 0) {
        printf("udg: FAILED socketpair errno=%d\n", errno); return 1;
    }
    for (int i = 0; i < SZ; i++) sbuf[i] = (unsigned char)(i * 37 + 11);
    struct iovec iov[2];
    iov[0].iov_base = sbuf;
    iov[0].iov_len = 7000;
    iov[1].iov_base = sbuf + 7000;
    iov[1].iov_len = SZ - 7000;
    struct msghdr mh;
    memset(&mh, 0, sizeof(mh));
    mh.msg_iov = iov;
    mh.msg_iovlen = 2;
    ssize_t s = sendmsg(sv[0], &mh, 0);
    if (s != SZ) {
        printf("udg: FAIL sendmsg=%d errno=%d\n", (int)s, errno); return 1;
    }
    struct iovec riov[2];
    riov[0].iov_base = rbuf;
    riov[0].iov_len = 5000;
    riov[1].iov_base = rbuf + 5000;
    riov[1].iov_len = SZ - 5000;
    struct msghdr rmh;
    memset(&rmh, 0, sizeof(rmh));
    rmh.msg_iov = riov;
    rmh.msg_iovlen = 2;
    ssize_t r = recvmsg(sv[1], &rmh, 0);
    if (r != SZ) {
        printf("udg: FAIL recvmsg=%d errno=%d\n", (int)r, errno); return 1;
    }
    if (memcmp(sbuf, rbuf, SZ) != 0) {
        printf("udg: FAIL content differs\n"); return 1;
    }
    printf("udg: PASS\n");
    return 0;
}
