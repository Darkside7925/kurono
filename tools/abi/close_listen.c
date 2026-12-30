#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/un.h>

int main(void) {
    char path[64];
    snprintf(path, sizeof(path), "/tmp/abi_lst_%d", (int)getpid());
    unlink(path);
    int l = socket(AF_UNIX, SOCK_STREAM, 0);
    if (l < 0) { printf("lst: FAILED socket errno=%d\n", errno); return 1; }
    struct sockaddr_un a;
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    strcpy(a.sun_path, path);
    if (bind(l, (struct sockaddr *)&a, sizeof(a)) != 0) { printf("lst: FAILED bind errno=%d\n", errno); return 1; }
    if (listen(l, 4) != 0) { printf("lst: FAILED listen errno=%d\n", errno); return 1; }
    int c = socket(AF_UNIX, SOCK_STREAM, 0);
    if (c < 0) { printf("lst: FAILED socket2 errno=%d\n", errno); return 1; }
    if (connect(c, (struct sockaddr *)&a, sizeof(a)) != 0) { printf("lst: FAILED connect errno=%d\n", errno); return 1; }
    close(l);
    unlink(path);
    char b[8];
    errno = 0;
    ssize_t n = recv(c, b, sizeof(b), MSG_DONTWAIT);
    if (n == 0 || (n < 0 && errno == ECONNRESET)) {
        printf("lst: PASS\n");
        return 0;
    }
    printf("lst: FAIL recv=%d errno=%d want 0 or ECONNRESET\n", (int)n, errno);
    return 1;
}
