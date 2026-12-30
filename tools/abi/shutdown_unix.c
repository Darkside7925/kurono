#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>

int main(void) {
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        printf("sdu: FAILED socketpair errno=%d\n", errno); return 1;
    }
    if (write(sv[0], "hi", 2) != 2) { printf("sdu: FAILED write errno=%d\n", errno); return 1; }
    if (shutdown(sv[0], SHUT_WR) != 0) { printf("sdu: FAILED shutdown errno=%d\n", errno); return 1; }
    fcntl(sv[1], F_SETFL, fcntl(sv[1], F_GETFL) | O_NONBLOCK);
    char b[16];
    ssize_t n = read(sv[1], b, sizeof(b));
    if (n != 2 || memcmp(b, "hi", 2) != 0) {
        printf("sdu: FAIL first read=%d errno=%d\n", (int)n, errno); return 1;
    }
    errno = 0;
    n = read(sv[1], b, sizeof(b));
    if (n != 0) {
        printf("sdu: FAIL eof read=%d errno=%d want 0\n", (int)n, errno); return 1;
    }
    printf("sdu: PASS\n");
    return 0;
}
