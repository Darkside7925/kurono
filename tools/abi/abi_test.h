// shared by the abi tests: prefix, checks, a hard end after 20 s
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <poll.h>
#include <pthread.h>
#include <time.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <sys/mman.h>
#include <sys/uio.h>
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf(T ": FAIL line %d %s: ", __LINE__, #c); printf(__VA_ARGS__); printf(" errno=%d\n", errno); fflush(stdout); } } while (0)
static inline long ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000 + t.tv_nsec / 1000000; }
static inline int done(void) { printf(T ": %s %d\n", fails ? "FAILED" : "PASS", fails); fflush(stdout); return fails != 0; }
