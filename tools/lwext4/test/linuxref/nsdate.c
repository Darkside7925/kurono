/*  nsdate - print CLOCK_MONOTONIC in nanoseconds; the ext4/LKL shell benches
 *  time their phases with it (Kurono's /proc/uptime has one-second resolution
 *  and busybox date has no %N). Static musl, runs on KLS and on Linux.
 *  (linuxref worker) */
#include <stdio.h>
#include <time.h>

int main(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 1;
    printf("%llu\n", (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec);
    return 0;
}
