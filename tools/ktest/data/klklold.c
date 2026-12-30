#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "klkl_proto.h"

#ifndef EPROTO
#define EPROTO 71
#endif

int main(void) {
    int fd = open("/dev/klkl", O_RDWR);
    if (fd < 0) {
        printf("FAIL open /dev/klkl errno=%d\n", errno);
        return 1;
    }
    struct KlklRegister reg;
    memset(&reg, 0, sizeof(reg));
    snprintf(reg.label, sizeof(reg.label), "%s", "OLDV1");
    reg.version = 1;   // what an older server sends
    reg.blkfd = -1;
    int r = ioctl(fd, KLKL_IOC_REGISTER, &reg);
    int e = errno;
    close(fd);
    struct stat st;
    int mounted = stat("/mnt/OLDV1", &st) == 0;
    if (r < 0 && e == EPROTO && !mounted) {
        printf("PASS old klkl server refused errno=%d\n", e);
        return 0;
    }
    printf("FAIL old klkl server rc=%d errno=%d mounted=%d\n", r, e, mounted);
    return 1;
}
