// tests exec of a 32-bit static binary from a vfork child. the i386 exec path used to
// destroy the address space shared with the suspended parent, so the test runs it
// both ways and checks the exit status.
#define _GNU_SOURCE
#include <spawn.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/wait.h>
extern char** environ;

static void logs(const char* s) { (void)!write(2, s, strlen(s)); }
static int fail(const char* why) {
    logs("VFORKEXEC: FAIL "); logs(why); logs("\n");
    return 1;
}

// mov ebx,42 ; mov eax,1 ; int 0x80 inside a one-segment ET_EXEC EM_386 image
static void mk_elf32(uint8_t* b) {
    memset(b, 0, 0x60);
    b[0] = 0x7f; b[1] = 'E'; b[2] = 'L'; b[3] = 'F'; b[4] = 1; b[5] = 1; b[6] = 1;
    b[16] = 2; b[18] = 3; b[20] = 1;
    uint32_t entry = 0x08048054, phoff = 52;
    memcpy(b + 24, &entry, 4); memcpy(b + 28, &phoff, 4);
    b[40] = 52; b[42] = 32; b[44] = 1;
    uint32_t pt = 1, off = 0, va = 0x08048000, fsz = 0x60, pf = 5, al = 0x1000;
    memcpy(b + 52, &pt, 4); memcpy(b + 56, &off, 4); memcpy(b + 60, &va, 4);
    memcpy(b + 64, &va, 4); memcpy(b + 68, &fsz, 4); memcpy(b + 72, &fsz, 4);
    memcpy(b + 76, &pf, 4); memcpy(b + 80, &al, 4);
    uint8_t code[12] = { 0xbb, 42, 0, 0, 0, 0xb8, 1, 0, 0, 0, 0xcd, 0x80 };
    memcpy(b + 0x54, code, 12);
}

int main(void) {
    uint8_t img[0x60];
    mk_elf32(img);
    int fd = open("/vfx32", O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (fd < 0) return fail("cannot create /vfx32");
    if (write(fd, img, sizeof img) != (ssize_t)sizeof img) return fail("short write /vfx32");
    close(fd);

    for (int i = 0; i < 4; i++) {
        pid_t pid; char* av[2] = { (char*)"/vfx32", 0 };
        int rc = posix_spawn(&pid, "/vfx32", 0, 0, av, environ);
        if (rc) return fail("posix_spawn failed");
        int st = 0;
        if (waitpid(pid, &st, 0) != pid) return fail("posix_spawn waitpid");
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 42) return fail("posix_spawn child status");
    }
    logs("[vfx] posix_spawn ok\n");

    for (int i = 0; i < 4; i++) {
        char* av[2] = { (char*)"/vfx32", 0 };
        pid_t pid = vfork();
        if (pid < 0) return fail("vfork failed");
        if (pid == 0) { execve("/vfx32", av, environ); _exit(99); }
        int st = 0;
        if (waitpid(pid, &st, 0) != pid) return fail("vfork waitpid");
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 42) return fail("vfork child status");
    }
    logs("[vfx] vfork+execve ok\n");
    logs("VFORKEXEC: PASS\n");
    return 0;
}
// end of file.
