#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>

static int srv_fd = -1;
static volatile int ready = 0;
static volatile int stop = 0;

static void *server_thread(void *arg) {
    (void)arg;
    if (write(srv_fd, "ABCDEFGH", 8) != 8) return NULL;
    __atomic_store_n(&ready, 1, __ATOMIC_RELEASE);
    usleep(300000);
    (void)!write(srv_fd, "IJKLMNOP", 8);
    return NULL;
}

static void *spinner(void *arg) {
    (void)arg;
    long spins = 0;
    while (!stop && spins++ < 40000000L) sched_yield();
    return NULL;
}

int main(void) {
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) { printf("rvt: FAILED socket errno=%d\n", errno); return 1; }
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    if (bind(lfd, (struct sockaddr *)&a, sizeof(a)) != 0) { printf("rvt: FAILED bind errno=%d\n", errno); return 1; }
    socklen_t al = sizeof(a);
    if (getsockname(lfd, (struct sockaddr *)&a, &al) != 0) { printf("rvt: FAILED getsockname errno=%d\n", errno); return 1; }
    if (listen(lfd, 1) != 0) { printf("rvt: FAILED listen errno=%d\n", errno); return 1; }
    int cfd = socket(AF_INET, SOCK_STREAM, 0);
    if (cfd < 0) { printf("rvt: FAILED socket2 errno=%d\n", errno); return 1; }
    if (connect(cfd, (struct sockaddr *)&a, sizeof(a)) != 0) { printf("rvt: FAILED connect errno=%d\n", errno); return 1; }
    srv_fd = accept(lfd, NULL, NULL);
    if (srv_fd < 0) { printf("rvt: FAILED accept errno=%d\n", errno); return 1; }
    struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    pthread_t st, sp;
    if (pthread_create(&st, NULL, server_thread, NULL) != 0) { printf("rvt: FAILED thread\n"); return 1; }
    if (pthread_create(&sp, NULL, spinner, NULL) != 0) { printf("rvt: FAILED spinner\n"); return 1; }
    for (int i = 0; i < 3000 && !__atomic_load_n(&ready, __ATOMIC_ACQUIRE); i++) usleep(1000);
    if (!__atomic_load_n(&ready, __ATOMIC_ACQUIRE)) { printf("rvt: FAILED no ready\n"); return 1; }

    char b1[16], b2[16];
    memset(b1, 0, sizeof(b1));
    memset(b2, 0, sizeof(b2));
    struct iovec iov[2];
    iov[0].iov_base = b1; iov[0].iov_len = 8;
    iov[1].iov_base = b2; iov[1].iov_len = 8;
    ssize_t n = readv(cfd, iov, 2);
    stop = 1;
    if (n != 8) { printf("rvt: FAIL readv=%d errno=%d\n", (int)n, errno); return 1; }
    if (iov[0].iov_base != b1 || iov[0].iov_len != 8) {
        printf("rvt: FAIL iovec array overwritten\n"); return 1;
    }
    if (memcmp(b1, "ABCDEFGH", 8) != 0) { printf("rvt: FAIL first vector '%s'\n", b1); return 1; }
    ssize_t m = recv(cfd, b2, 8, 0);
    if (m != 8) { printf("rvt: FAIL second recv=%d errno=%d\n", (int)m, errno); return 1; }
    if (memcmp(b2, "IJKLMNOP", 8) != 0) { printf("rvt: FAIL second vector '%s'\n", b2); return 1; }
    printf("rvt: PASS\n");
    return 0;
}
