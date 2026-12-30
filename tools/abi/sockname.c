#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <stddef.h>

static int fails;
#define FAIL(...) do { printf("sn: FAIL "); printf(__VA_ARGS__); printf("\n"); fails++; } while (0)

int main(void) {
    char path[108];
    snprintf(path, sizeof(path), "/tmp/abi_sn_%d", (int)getpid());
    unlink(path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) { printf("sn: FAILED socket errno=%d\n", errno); return 1; }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strcpy(addr.sun_path, path);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        printf("sn: FAILED bind errno=%d\n", errno); return 1;
    }
    socklen_t len = sizeof(addr);
    memset(&addr, 0xaa, sizeof(addr));
    int r = getsockname(fd, (struct sockaddr *)&addr, &len);
    size_t full = offsetof(struct sockaddr_un, sun_path) + strlen(path) + 1;
    if (r != 0) FAIL("getsockname ret=%d errno=%d", r, errno);
    else if (addr.sun_family != AF_UNIX) FAIL("family=%d", (int)addr.sun_family);
    else if (strcmp(addr.sun_path, path) != 0) FAIL("path='%s'", addr.sun_path);
    else if (len != full) FAIL("addrlen=%u want=%u", (unsigned)len, (unsigned)full);
    else printf("sn: OK bound\n");

    /* short buffer: the returned length is still the full length */
    struct sockaddr_un sa2;
    memset(&sa2, 0, sizeof(sa2));
    socklen_t l2 = 4;
    r = getsockname(fd, (struct sockaddr *)&sa2, &l2);
    if (r != 0) FAIL("getsockname short ret=%d errno=%d", r, errno);
    else if (l2 != full) FAIL("short addrlen=%u want=%u", (unsigned)l2, (unsigned)full);
    else if (sa2.sun_family != AF_UNIX) FAIL("short family=%d", (int)sa2.sun_family);
    else printf("sn: OK short\n");
    close(fd);
    unlink(path);

    int sp[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sp) != 0) {
        printf("sn: FAILED socketpair errno=%d\n", errno); return 1;
    }
    memset(&addr, 0, sizeof(addr));
    len = sizeof(addr);
    r = getsockname(sp[0], (struct sockaddr *)&addr, &len);
    if (r != 0) FAIL("sp getsockname ret=%d errno=%d", r, errno);
    else if (addr.sun_family != AF_UNIX) FAIL("sp family=%d", (int)addr.sun_family);
    else if (len < sizeof(sa_family_t)) FAIL("sp addrlen=%u", (unsigned)len);
    else printf("sn: OK sp_name\n");

    memset(&addr, 0, sizeof(addr));
    len = sizeof(addr);
    r = getpeername(sp[0], (struct sockaddr *)&addr, &len);
    if (r != 0) FAIL("sp getpeername ret=%d errno=%d", r, errno);
    else if (addr.sun_family != AF_UNIX) FAIL("sp peer family=%d", (int)addr.sun_family);
    else if (len < sizeof(sa_family_t)) FAIL("sp peer addrlen=%u", (unsigned)len);
    else printf("sn: OK sp_peer\n");
    close(sp[0]); close(sp[1]);

    int lone = socket(AF_UNIX, SOCK_STREAM, 0);
    if (lone >= 0) {
        len = sizeof(addr);
        errno = 0;
        r = getpeername(lone, (struct sockaddr *)&addr, &len);
        if (r == 0) FAIL("lone getpeername succeeded");
        else if (errno != ENOTCONN) FAIL("lone getpeername errno=%d want ENOTCONN", errno);
        else printf("sn: OK notconn\n");
        close(lone);
    }

    if (fails) { printf("sn: FAILED %d\n", fails); return 1; }
    printf("sn: PASS\n");
    return 0;
}
