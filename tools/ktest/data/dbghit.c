// write a watched word at a fixed address: kurono.dbgwatch=0x2A0000000000 must see it.
#include <sys/mman.h>
#include <unistd.h>
int main(void) {
    void* p = mmap((void*)0x2A0000000000UL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (p != (void*)0x2A0000000000UL) return 1;
    *(volatile unsigned*)p = 0x80000000u;
    if (*(volatile unsigned*)p != 0x80000000u) return 1;
    write(1, "dbghit done\n", 12);
    return 0;
}
