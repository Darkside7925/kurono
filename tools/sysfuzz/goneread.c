// one thread reads files, folders, sockets and names into a buffer, another takes the buffer away and gives it
// back all the time. every call must end with data or an error, never with a stopped kernel.
//   musl-gcc -O1 -static -o goneread goneread.c && ./goneread SECONDS          only in a vm
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
enum { LEN = 1 << 20 };
#define V ((char*)0x700000000000ul)
static volatile int stop;
static volatile long good, bad, turns;
static void* taker(void* a) {
    (void)a;
    while (!stop) {
        mmap(V, LEN, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        for (volatile int i = 0; i < 2000 + (int)(turns % 7) * 3000; i++) {}
        munmap(V, LEN);
        turns++;
    }
    return 0;
}
static void note(long r) { __atomic_add_fetch(r >= 0 ? &good : &bad, 1, __ATOMIC_RELAXED); }
static void* reader(void* a) {
    const int kind = (int)(long)a;
    int f = open(kind == 1 ? "/system/bin/busybox" : "/tmp/gone.dat", O_RDONLY), d = open("/etc", O_RDONLY | O_DIRECTORY), p[2], q[2];
    socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, p);
    socketpair(AF_UNIX, SOCK_DGRAM, 0, q);
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(7000 + kind), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    int u = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    bind(u, (void*)&to, sizeof to);
    static char src[8192];
    while (!stop) switch (kind) {
        case 0: case 1: lseek(f, 0, 0); note(read(f, V, LEN)); break;
        case 2: note(pread(f, V + 5, LEN - 5, 4096)); lseek(d, 0, 0); note(syscall(SYS_getdents64, d, V, 65536)); break;
        case 3: note(readlink("/proc/self/exe", V, 4096)); note(syscall(SYS_getcwd, V + 4090, 4096)); { struct timespec* t = (void*)(V + 4088); note(syscall(SYS_clock_gettime, 0, t)); } break;
        case 4: if (write(p[1], src, sizeof src) < 0) {} note(recv(p[0], V, sizeof src, MSG_DONTWAIT)); break;
        case 5: if (sendto(q[1], src, 6000, MSG_DONTWAIT, 0, 0) < 0) {} note(recv(q[0], V, 8000, MSG_DONTWAIT)); { socklen_t* l = (void*)(V + 512); note(syscall(SYS_getsockname, u, V, l)); } break;
        default: sendto(u, src, 1000, 0, (void*)&to, sizeof to); note(read(u, V, 4096)); note(syscall(SYS_bind, u, V, 16)); break;
    }
    return 0;
}
int main(int c, char** v) {
    const int secs = c > 1 ? atoi(v[1]) : 8;
    char* b = malloc(LEN); memset(b, 7, LEN);
    int f = open("/tmp/gone.dat", O_CREAT | O_TRUNC | O_WRONLY, 0644);
    for (int i = 0; i < 4; i++) if (write(f, b, LEN) != LEN) { printf("goneread FAILED no room\n"); return 1; }
    close(f);
    pthread_t t[8];
    pthread_create(&t[0], 0, taker, 0);
    for (long k = 0; k < 7; k++) pthread_create(&t[k + 1], 0, reader, (void*)k);
    sleep((unsigned)secs);
    stop = 1;
    for (int k = 0; k < 8; k++) pthread_join(t[k], 0);
    unlink("/tmp/gone.dat");
    printf("goneread %s %ld calls got data, %ld an error, %ld times taken away\n", good && bad && turns ? "PASS" : "FAILED", good, bad, turns);
    return 0;
}
