// icebp (0xf1): a #DB from any ordinary program.
#include <signal.h>
#include <stdlib.h>
#include <unistd.h>
static volatile int g_got;
static void on(int s) { g_got = s; }
int main(int argc, char** argv) {
    int n = argc > 1 ? atoi(argv[1]) : 1;
    if (n < 1 || n > 20000) n = 1;
    signal(SIGTRAP, on);
    for (int i = 0; i < n; i++) {
        g_got = 0;
        __asm__ volatile(".byte 0xf1" ::: "memory");
        if (g_got != SIGTRAP) { write(1, "int1 missing\n", 13); return 1; }
    }
    write(1, "int1 ok\n", 8);
    return 0;
}
