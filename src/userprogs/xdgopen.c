// xdg-open: ask the desktop to open a file or a web address with the right program
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <limits.h>
#include <stdbool.h>
#include <sys/socket.h>
#include <sys/un.h>
#include "../kui/kui_launch_proto.h"

static int hex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    c |= 0x20;
    return (c >= 'a' && c <= 'f') ? c - 'a' + 10 : -1;
}

int main(int argc, char** argv) {
    if (argc != 2 || !argv[1][0]) { fprintf(stderr, "usage: xdg-open FILE|URL\n"); return 1; }
    const char* a = argv[1];
    char path[PATH_MAX], dec[PATH_MAX];
    if (!strncmp(a, "http://", 7) || !strncmp(a, "https://", 8)) {
        snprintf(path, sizeof(path), "%s", a);
    } else {
        if (!strncmp(a, "file://", 7)) {   // %20 and friends back to bytes
            size_t n = 0;
            for (const char* s = a + 7; *s && n + 1 < sizeof(dec); s++) {
                if (*s == '%' && s[1] && s[2] && hex(s[1]) >= 0 && hex(s[2]) >= 0) { dec[n++] = (char)(hex(s[1]) * 16 + hex(s[2])); s += 2; }
                else dec[n++] = *s;
            }
            dec[n] = 0;
            a = dec;
        }
        if (!realpath(a, path)) { perror("xdg-open"); return 2; }
    }
    struct KuiLaunchMsg m;
    memset(&m, 0, sizeof(m));
    if (strlen(path) >= sizeof(m.arg)) { fprintf(stderr, "xdg-open: path too long\n"); return 3; }
    m.magic = KUI_LAUNCH_MAGIC;
    m.kind = KUI_LAUNCH_OPEN;
    m.arg_len = (uint32_t)strlen(path);
    memcpy(m.arg, path, m.arg_len);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", KUI_LAUNCH_PATH);
    if (fd < 0 || connect(fd, (struct sockaddr*)&sa, sizeof(sa)) || write(fd, &m, sizeof(m)) != (ssize_t)sizeof(m)) {
        perror("xdg-open: desktop");
        return 3;
    }
    struct KuiLaunchReply r;
    size_t have = 0;
    while (have < sizeof(r)) {
        ssize_t k = read(fd, (char*)&r + have, sizeof(r) - have);
        if (k <= 0) return 3;
        have += (size_t)k;
    }
    if (r.magic != KUI_LAUNCH_REPLY || !r.ok) { fprintf(stderr, "xdg-open: %.63s\n", r.why); return 4; }
    return 0;
}
