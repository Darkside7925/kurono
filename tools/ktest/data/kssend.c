// one request to the settings service, the answer goes to the serial log. test client, not the Settings app.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include "settings_proto.h"

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    struct KssReq r;
    struct KssReply rp;
    memset(&r, 0, sizeof(r));
    memset(&rp, 0, sizeof(rp));
    r.magic = KSS_MAGIC;
    const int set = !strcmp(argv[1], "set");
    r.kind = set ? KSS_SET : KSS_ACTION;
    if (set) {   // set KEY VAL; a "|" in KEY stands for a newline
        snprintf(r.key, sizeof(r.key), "%s", argv[2]);
        for (char* c = r.key; *c; c++) if (*c == '|') *c = '\n';
        snprintf(r.val, sizeof(r.val), "%s", argc > 3 ? argv[3] : "");
    } else {     // act NAME [ARG] [UVAL]
        snprintf(r.action, sizeof(r.action), "%s", argv[2]);
        if (argc > 3) snprintf(r.arg, sizeof(r.arg), "%s", argv[3]);
        if (argc > 4) r.uval = (uint32_t)atoi(argv[4]);
    }
    struct sockaddr_un a;
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    strcpy(a.sun_path, KSS_PATH);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    FILE* k = fopen("/dev/kmsg", "w");
    if (!k) return 2;
    if (fd < 0 || connect(fd, (struct sockaddr*)&a, sizeof(a)) || write(fd, &r, sizeof(r)) != (ssize_t)sizeof(r)) {
        fprintf(k, "@@R %s no-service uid=%u\n", argv[2], (unsigned)getuid());
        return 1;
    }
    size_t got = 0;
    while (got < sizeof(rp)) {
        ssize_t n = read(fd, (char*)&rp + got, sizeof(rp) - got);
        if (n > 0) got += (size_t)n;
        else usleep(20000);
    }
    rp.why[63] = 0;
    fprintf(k, "@@R %s ok=%u %s uid=%u\n", argv[2], rp.ok, rp.why, (unsigned)getuid());
    return 0;
}
