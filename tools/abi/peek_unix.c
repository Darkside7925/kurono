#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>

static int check(int type, const char *name, int dgram) {
    int sv[2];
    if (socketpair(AF_UNIX, type, 0, sv) != 0) { printf("pku: FAILED socketpair errno=%d\n", errno); return 1; }
    char msg[5] = "hello";
    if (dgram) {
        if (send(sv[0], msg, 5, 0) != 5) { printf("pku: FAIL send errno=%d\n", errno); return 1; }
    } else {
        if (write(sv[0], msg, 5) != 5) { printf("pku: FAIL write errno=%d\n", errno); return 1; }
    }
    char a[16], b[16];
    memset(a, 0, sizeof(a)); memset(b, 0, sizeof(b));
    ssize_t n1 = recv(sv[1], a, 5, MSG_PEEK | MSG_DONTWAIT);
    if (n1 != 5 || memcmp(a, msg, 5) != 0) {
        printf("pku: FAIL %s peek n=%d errno=%d\n", name, (int)n1, errno); close(sv[0]); close(sv[1]); return 1;
    }
    ssize_t n2 = recv(sv[1], b, 5, MSG_DONTWAIT);
    if (n2 != 5 || memcmp(b, msg, 5) != 0) {
        printf("pku: FAIL %s after peek n=%d errno=%d\n", name, (int)n2, errno); close(sv[0]); close(sv[1]); return 1;
    }
    close(sv[0]); close(sv[1]);
    return 0;
}

int main(void) {
    if (check(SOCK_STREAM, "stream", 0)) return 1;
    if (check(SOCK_DGRAM, "dgram", 1)) return 1;
    printf("pku: PASS\n");
    return 0;
}
