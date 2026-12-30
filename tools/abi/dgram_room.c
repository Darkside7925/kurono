#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/socket.h>

int main(void) {
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) != 0) {
        printf("dgr: FAILED socketpair errno=%d\n", errno); return 1;
    }
    int fl = fcntl(sv[0], F_GETFL, 0);
    fcntl(sv[0], F_SETFL, fl | O_NONBLOCK);
    size_t sz = 40000;
    char *a = malloc(sz), *b = malloc(sz), *r = malloc(sz);
    if (!a || !b || !r) { printf("dgr: FAILED malloc\n"); return 1; }
    memset(a, 'A', sz);
    memset(b, 'B', sz);
    ssize_t s1 = send(sv[0], a, sz, 0);
    if (s1 != (ssize_t)sz) { printf("dgr: FAIL first send=%d errno=%d\n", (int)s1, errno); return 1; }
    errno = 0;
    ssize_t s2 = send(sv[0], b, sz, 0);
    if (s2 == (ssize_t)sz) {
        printf("dgr: OK both queued\n");
    } else if (s2 < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        printf("dgr: OK eagain\n");
    } else {
        printf("dgr: FAIL second send cut to %d errno=%d\n", (int)s2, errno);
        return 1;
    }
    ssize_t n = recv(sv[1], r, sz, 0);
    if (n != (ssize_t)sz || memcmp(r, a, sz) != 0) {
        printf("dgr: FAIL first recv=%d\n", (int)n); return 1;
    }
    printf("dgr: PASS\n");
    return 0;
}
