// a terminal reply left in a pty input ring is dropped whole; the canonical
// record lengths must shrink with it so the next read gets only the typed keys.
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

static int fail(const char* why) {
    printf("FAIL %s\n", why);
    printf("PTYREPLY FAIL\n");
    return 1;
}

int main(void) {
    int m = posix_openpt(O_RDWR | O_NOCTTY);
    if (m < 0) return fail("posix_openpt");
    if (grantpt(m) != 0) return fail("grantpt");
    if (unlockpt(m) != 0) return fail("unlockpt");
    char* sn = ptsname(m);
    if (!sn) return fail("ptsname");
    int s = open(sn, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (s < 0) return fail("open slave");

    int to_child[2], to_parent[2];
    if (pipe(to_child) != 0 || pipe(to_parent) != 0) return fail("pipe");
    pid_t pid = fork();
    if (pid < 0) return fail("fork");
    if (pid == 0) {
        close(m); close(to_child[1]); close(to_parent[0]);
        if (dup2(s, 0) < 0 || dup2(s, 1) < 0 || dup2(s, 2) < 0) _exit(2);
        close(s);
        struct termios t;
        if (tcgetattr(0, &t) != 0) _exit(3);
        t.c_iflag = 0; t.c_oflag = 0; t.c_lflag = 0;
        t.c_cc[VMIN] = 1; t.c_cc[VTIME] = 0;
        if (tcsetattr(0, TCSANOW, &t) != 0) _exit(4);
        char c = 'r';
        if (write(to_parent[1], &c, 1) != 1) _exit(5);
        if (read(to_child[0], &c, 1) != 1) _exit(6);
        if (tcgetattr(0, &t) != 0) _exit(7);
        t.c_lflag = ICANON;
        if (tcsetattr(0, TCSANOW, &t) != 0) _exit(8);
        _exit(0);
    }
    close(to_child[0]); close(to_parent[1]);
    char c;
    if (read(to_parent[0], &c, 1) != 1) return fail("child raw sync");
    // a device-attributes reply the program asked for, then typed keys
    const char seq[] = "\033[?1;2c" "AB\n";
    if (write(m, seq, sizeof(seq) - 1) != (ssize_t)(sizeof(seq) - 1)) return fail("write master");
    c = 'g';
    if (write(to_child[1], &c, 1) != 1) return fail("child go sync");
    int st = 0;
    if (waitpid(pid, &st, 0) < 0) return fail("waitpid");
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) return fail("child failed");
    char buf[64];
    ssize_t n = read(s, buf, sizeof(buf));
    if (n < 0) {
        if (errno == EAGAIN) return fail("no input for the reader");
        return fail("read slave");
    }
    if (n != 3 || memcmp(buf, "AB\n", 3) != 0) {
        printf("FAIL read n=%zd data=", n);
        for (ssize_t i = 0; i < n && i < 32; i++) printf("%02x", (unsigned char)buf[i]);
        printf("\n");
        printf("PTYREPLY FAIL\n");
        return 1;
    }
    printf("PTYREPLY PASS n=%zd\n", n);
    return 0;
}
