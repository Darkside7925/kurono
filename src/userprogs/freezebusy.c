// freezebusy: ring-3 busy load for kurono.freezetest=6. spins arithmetic and
// calls clock_gettime now and then until argv[1] seconds have passed.
#include <stdint.h>
#include <stdlib.h>
#include <time.h>

int main(int argc, char** argv) {
    long secs = (argc > 1) ? atol(argv[1]) : 180;
    if (secs < 1) secs = 1;
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 1;
    long end = ts.tv_sec + secs;
    volatile uint64_t x = 0x9E3779B97F4A7C15ull;
    for (;;) {
        for (int i = 0; i < 2000000; i++) {
            x ^= x << 13; x ^= x >> 7; x ^= x << 17;
            x += 0x2545F4914F6CDD1Dull;
        }
        if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) break;
        if (ts.tv_sec >= end) break;
    }
    return (int)(x & 1);
}
// end of file.
